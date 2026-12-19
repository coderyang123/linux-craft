# 阶段二（第四周）：从源码到进程——GCC 四阶段、ELF 解剖与动静态链接实战

> **本节学法**
> ：不要干背概念图！本节用仓库里准备好的极简双文件实验项目 [exercises/w04_elf_lab/](../../labs/lab02_craft_utils/exercises/w04_elf_lab/)（
> `calc.h` + `calc.c` + `main.c`）**一镜到底**，亲手跑出 `.i`/`.s`/`.o`/ELF/`.a`/`.so`，用 `nm`、`objdump`、`readelf`、`ldd` 和
> `gdb` 亲眼看到每一条原理的真实字节与地址。（注：Ubuntu 24.04 默认 `gcc` 为 13.3，以下命令均显式使用 `gcc-14`。）

先打开并读一遍这 3 个极简文件（总计不到 40 行），记住我们故意在 `calc.c` 里埋下的 5 种符号：

- `int g_magic = 0x11223344;` —— 已初始化非零全局变量（进入 **`.data`**）
- `uint8_t g_zero_buf[65'536];` —— **64 KB** 零初始化全局数组（进入 **`.bss`**，等会儿亲眼验证它占磁盘 0 字节！）
- `const char g_banner[] = "craft-elf-lab";` —— 只读常量数据（进入 **`.rodata`**）
- `static int helper_bias(int x)` —— 模块内部函数（符号表里应为小写 **`t`**）
- `int calc_add(int a, int b)` —— 对外导出函数（符号表里应为大写 **`T`**）

先建一个干净的临时实验目录，后面的所有命令都在 **仓库根目录**执行：

```bash
mkdir -p /tmp/w04
```

---

## 1. 拆解 GCC 四阶段：一行 `gcc` 背后藏着 4 个独立工具

平时敲一句 `gcc main.c calc.c -o app`，GCC 驱动器实际依次执行了 4 步：

```text
  .c / .h  ──[-E 预处理 cpp]──>  .i (纯 C 文本)
           ──[-S 编译 cc1]────>  .s (CPU 汇编文本)
           ──[-c 汇编 as]─────>  .o (可重定位目标文件, 外部地址暂填 0!)
           ──[链接 ld]────────>  ELF 可执行文件 (合并节区 + 回填所有地址!)
```

### 动手实验 1：亲眼看 `.o` 里的“空洞地址”如何在链接时被填平

依次执行：

```bash
# 阶段 1: 预处理（可打开 /tmp/w04/main.i 末尾看看 #include "calc.h" 被完整贴进来了）
gcc-14 -std=c23 -E labs/lab02_craft_utils/exercises/w04_elf_lab/main.c -o /tmp/w04/main.i
tail -n 25 /tmp/w04/main.i

# 阶段 2: 编译为 Intel 风格汇编（试试把 -O0 换成 -O2 对比 helper_bias 是否被直接内联！）
gcc-14 -std=c23 -O0 -S -masm=intel labs/lab02_craft_utils/exercises/w04_elf_lab/calc.c -o /tmp/w04/calc_O0.s
gcc-14 -std=c23 -O2 -S -masm=intel labs/lab02_craft_utils/exercises/w04_elf_lab/calc.c -o /tmp/w04/calc_O2.s
cat /tmp/w04/calc_O2.s

# 阶段 3: 分别把两个 .c 汇编成独立的 .o（注意：此时 calc.o 和 main.o 互相不知道对方的存在！）
gcc-14 -std=c23 -Wall -Wextra -pedantic -g -c labs/lab02_craft_utils/exercises/w04_elf_lab/calc.c -o /tmp/w04/calc.o
gcc-14 -std=c23 -Wall -Wextra -pedantic -g -c labs/lab02_craft_utils/exercises/w04_elf_lab/main.c -o /tmp/w04/main.o

# 阶段 4: 链接成最终 ELF 可执行文件
gcc-14 /tmp/w04/main.o /tmp/w04/calc.o -o /tmp/w04/app
/tmp/w04/app
```

现在做最关键的对比： **用 `objdump -d -r` 看链接前的 `main.o` vs 链接后的 `app`**！

```bash
# 链接前：查看 main.o 的机器码 (-d) 和重定位表 (-r)
objdump -d -r -M intel /tmp/w04/main.o

# 链接后：查看 app 里同一个 main 函数
objdump -d -M intel --disassemble=main /tmp/w04/app
```

盯紧调用 `calc_add(3, 4)` 的那一行对比：

```text
【链接前 main.o】编译器根本不知道 calc_add 在哪，机器码里先填 4 个 00 占位，再留一张“重定位工单”：
  16:  e8 00 00 00 00        call   1b <main+0x1b>
       17: R_X86_64_PLT32    calc_add-0x4       <-- 留给链接器 ld 的工单：请在偏移 0x17 填上 calc_add！

【链接后 app】链接器把 calc.o 拼进来（calc_add 最终落在 0x11d5），算好相对偏移 0x11d5 - 0x1164 = 0x71，回填进机器码！
  115f:  e8 71 00 00 00      call   11d5 <calc_add>
```

**这一瞬间你就真正懂了什么是“编译”和“链接”的分工**：

- 编译（`-c`）只处理单个 `.c` 文件；凡是外部函数/变量（`calc_add`、`g_magic`、`printf`），机器码里全部填 `00 00 00 00` 占位，并在
  `.rela.text` 里记一条重定位工单。
- 链接（`ld`）把所有 `.o` 的同类节区（`.text` 拼 `.text`，`.data` 拼 `.data`）合并分配好地址，再逐条核销工单，把每一个
  `00 00 00 00` 精准填成真实偏移！

---

## 2. 解剖 ELF 双视图：亲眼证明 64 KB 的 `.bss` 占磁盘 0 字节

Linux 上的 `.o`、可执行文件、`.so` 和 Core Dump 全部采用统一的 **ELF** 格式。为什么 ELF 同时有 **Section（节区）** 和
**Segment（段）** 两套视角？

- **链接视图（Section，供 `ld` / `objdump`）**：按语义细分（`.text`、`.rodata`、`.data`、`.bss`、`.symtab` 等），方便链接器拼装和工具分析。
- **执行视图（Segment，供 Linux 内核 `execve` 加载）**：内核加载程序时根本不在乎什么 `.rodata` 或 `.eh_frame`，内核只关心
  **内存页权限（`R`、`R E`、`RW`）**！所以链接器把相同权限的多个 Section 打包成一个页对齐（4 KB = `0x1000`）的 `PT_LOAD`
  Segment，供内核一次性 `mmap` 进进程虚拟地址空间。

### 动手实验 2：对照真实输出读懂 `readelf -h / -S / -l`

运行下面 4 条命令：

```bash
ls -lh /tmp/w04/app
readelf -h /tmp/w04/app
readelf -S -W /tmp/w04/app | grep -E "Name|interp|plt|text|rodata|dynamic|got|data|bss|symtab|dynsym"
readelf -l -W /tmp/w04/app
```

对照我们实测得到的真实输出，学会看懂每一个关键数字：

#### (1) 先看文件大小 vs `.bss` 大小

```text
$ ls -lh /tmp/w04/app
-rwxrwxrwx ... 19K ... /tmp/w04/app
```

整个可执行文件在磁盘上只有 **19 KB**！但 `calc.c` 里明明定义了一个 **64 KB (`65536` 字节)** 的全局数组 `g_zero_buf`！它去哪了？

#### (2) 看 `readelf -S`（Section 链接视图）

```text
  [Nr] Name      Type      Address          Off    Size   Flg
  [16] .text     PROGBITS  0000000000001060 001060 000198  AX   # 机器指令（只读可执行）
  [18] .rodata   PROGBITS  0000000000002000 002000 00006e   A   # 只读常量（g_banner、格式串）
  [25] .data     PROGBITS  0000000000004000 003000 000014  WA   # 非零全局变量（g_magic）
  [26] .bss      NOBITS    0000000000004020 003014 010020  WA   # ★ 关键！类型是 NOBITS！
  [34] .symtab   SYMTAB    0000000000000000 003878 000420       # 无 A 标志：运行期不加载进内存
```

盯紧第 26 行 `.bss`：

- `Type = NOBITS`：意思是“文件里 **不存任何字节**”！
- `Size = 0x10020`（十进制 `65,568` 字节，正是我们的 64 KB `g_zero_buf` 加少量运行时变量）！
- 因为所有位都是 0，没必要往磁盘里白白写 64 KB 的零；内核加载程序时只需把这部分虚拟内存映射到系统的零页（按需分配清零物理页）即可。

#### (3) 看 `readelf -l`（Segment 执行视图）

```text
Program Headers:
  Type    Offset   VirtAddr  FileSiz  MemSiz   Flg Align
  INTERP  0x000318 0x000318  0x0001c  0x0001c  R   0x1    -> /lib64/ld-linux-x86-64.so.2
  LOAD    0x000000 0x000000  0x00628  0x00628  R   0x1000 -> ELF头 / .dynsym / .rela.*
  LOAD    0x001000 0x001000  0x00205  0x00205  R E 0x1000 -> .plt / .text (可执行不可写)
  LOAD    0x002000 0x002000  0x001a4  0x001a4  R   0x1000 -> .rodata (只读，写即 SIGSEGV!)
  LOAD    0x002db8 0x003db8  0x0025c  0x10288  RW  0x1000 -> .dynamic / .got / .data / .bss
```

**破案了！** 看最后一个 `RW` 的 `LOAD` 段：

- `FileSiz = 0x00025c`（磁盘只占 604 字节）
- `MemSiz  = 0x010288`（映射进进程内存却占 66,184 字节）
- 两者差值正好就是 `.bss` 的 `0x10020`！内核加载 `PT_LOAD` 时规定：超出 `FileSiz` 到 `MemSiz` 的那部分内存，一律自动清零！

> **顺便看一眼 `readelf -h` 的 `Type` 字段**：
> 现代 Ubuntu 24.04 编译出来的可执行文件 `Type` 显示为 **`DYN (Position-Independent Executable file)`**。这是因为现代
> Linux 默认开启了 **PIE（位置无关可执行文件）**，让可执行文件每次启动也能随机加载到不同虚拟基址（配合 ASLR 防止缓冲区溢出攻击）。

---

## 3. 符号表（`nm`）、静态库（`.a`）链接顺序陷阱与共享库（`.so`）

### 3.1 用 `nm` 看懂符号可见性（回扣第 3 周的 `static`）

运行：

```bash
nm /tmp/w04/calc.o
nm /tmp/w04/main.o
```

真实输出：

```text
# nm calc.o
0000000000000000 r CALC_SCALE     # 小写 r：static constexpr 局部只读常量（每个 .o 私有！）
0000000000000013 T calc_add       # 大写 T：全局 .text 函数（对外导出）
0000000000000008 R g_banner       # 大写 R：全局 .rodata 只读符号
0000000000000000 D g_magic        # 大写 D：全局 .data 已初始化符号
0000000000000000 B g_zero_buf     # 大写 B：全局 .bss 零值符号
0000000000000000 t helper_bias    # 小写 t：static 局部函数（对外完全不可见！）

# nm main.o
0000000000000000 r CALC_SCALE
                 U calc_add       # U = Undefined：需要链接器在别的 .o / 库里帮我找！
                 U g_banner
                 U g_magic
                 U g_zero_buf
0000000000000000 T main
                 U printf
```

规律极其清晰： **大写字母 = 全局对外导出，小写字母 = 本翻译单元 `static` 私有，`U` = 外部未定义需求**！

### 3.2 动手实验 3：静态库（`.a`）为什么把顺序放反就会 `undefined reference`？

静态库 `.a` 的本质非常朴素：它甚至不是链接器生成的，而是 `ar` 命令把一堆 `.o` 原封不动打包在一起的归档包（类似 `.tar`）。

亲手打包并故意放反顺序试试：

```bash
# 打包静态库
ar rcs /tmp/w04/libcalc.a /tmp/w04/calc.o

# 【错误顺序】把静态库放在调用者 main.o 前面 -> 必定报错！
gcc /tmp/w04/libcalc.a /tmp/w04/main.o -o /tmp/w04/app_bad

# 【正确顺序】调用者在前，被依赖的静态库在后 -> 成功！
gcc /tmp/w04/main.o /tmp/w04/libcalc.a -o /tmp/w04/app_static && /tmp/w04/app_static
```

**底层原理解密（链接器的单遍 `E / U / D` 扫描算法）**：
链接器 `ld` **从左到右**扫描命令行参数，手里维护三个集合：已收录的目标文件 `E`、尚未找到定义的符号 `U`、已定义的符号 `D`。

- 遇到普通 `.o` 文件时：无条件收入 `E`，更新 `D` 和 `U`。
- 遇到静态库 `.a` 文件时：链接器 **只挑出那些能解决当前 `U` 中未定义符号的 `.o` 成员**，其余直接丢弃！
- 所以当你把 `libcalc.a` 放在 `main.o` **前面**时：链接器扫到 `libcalc.a` 时，`U` 还是 **空的**！它认为“没人需要
  `libcalc.a` 里的东西”，直接把整个 `libcalc.a` 扔掉了；紧接着扫到 `main.o` 才发现 `U` 里多了 `calc_add`，但后面已经没有库了——于是立刻报
  `undefined reference to 'calc_add'`！
- **铁律**：命令行里 **依赖方永远写在被依赖库的前面**（`app.o -lfoo -lbar`）。

### 3.3 动手实验 4：共享库（`.so`）与 `RUNPATH`（`$ORIGIN`）

现在把 `calc.c` 编成动态共享库 `libcalc.so`：

```bash
# 1. 编译位置无关代码 (-fPIC) 并生成共享库 (-shared)
gcc-14 -std=c23 -Wall -Wextra -pedantic -fPIC -shared \
    labs/lab02_craft_utils/exercises/w04_elf_lab/calc.c \
    -o /tmp/w04/libcalc.so

# 2. 链接动态库（但暂不写 RUNPATH）
gcc-14 -std=c23 -Wall -Wextra -pedantic \
    labs/lab02_craft_utils/exercises/w04_elf_lab/main.c \
    -L/tmp/w04 -lcalc -o /tmp/w04/app_so_fail

# 3. 尝试运行：编译链接成功了，运行时却找不到 libcalc.so！
/tmp/w04/app_so_fail
```

你会亲眼看到生产运维最经典的报错：

```text
/tmp/w04/app_so_fail: error while loading shared libraries: libcalc.so: cannot open shared object file: No such file or directory
```

为什么？因为 `-L/tmp/w04` 只告诉 **编译期链接器 `ld`** 去哪找库， **不会**写进最终 ELF 里；运行期动态链接器 `ld-linux.so`
默认只去 `/lib`、`/usr/lib` 和 `/etc/ld.so.cache` 里找！

**工程级解法：用 `-Wl,-rpath,'$ORIGIN'` 嵌入相对搜索路径**（`$ORIGIN` 是动态链接器识别的特殊令牌，代表“可执行文件自身所在目录”）：

```bash
gcc-14 -std=c23 -Wall -Wextra -pedantic \
    labs/lab02_craft_utils/exercises/w04_elf_lab/main.c \
    -L/tmp/w04 -lcalc -Wl,-rpath,'$ORIGIN' \
    -o /tmp/w04/app_so

# 用 readelf -d 和 ldd 验证 RUNPATH 生效
readelf -d /tmp/w04/app_so | grep -E "NEEDED|RUNPATH"
ldd /tmp/w04/app_so
/tmp/w04/app_so
```

真实输出：

```text
 0x0000000000000001 (NEEDED)             Shared library: [libcalc.so]
 0x0000000000000001 (NEEDED)             Shared library: [libc.so.6]
 0x000000000000001d (RUNPATH)            Library runpath: [$ORIGIN]
        libcalc.so => /tmp/w04/libcalc.so (0x0000765c...)
```

`ld-linux.so` 查找共享库的完整优先级顺序：

1. `DT_RPATH`（老字段，仅在未设 `DT_RUNPATH` 时生效）
2. 环境变量 `LD_LIBRARY_PATH`（临时调试用，生产环境不要滥用）
3. `DT_RUNPATH`（现代 GCC `-Wl,-rpath,...` 默认写入此字段，推荐配合 `'$ORIGIN/../lib'`）
4. `/etc/ld.so.cache`（`ldconfig` 缓存）
5. 系统默认路径 `/lib`、`/usr/lib`

---

## 4. PLT/GOT 动态链接的真相：用 GDB 亲眼抓拍延迟绑定 + 现代 Ubuntu 安全默认机制

当你的代码调用 `libc.so.6` 里的 `printf` 时，编译期根本不知道 `libc.so.6` 运行时会被映射到哪个随机地址，而且代码段 `.text`
是**只读（`R E`）**的，运行期不能直接修改指令里的目标地址。

怎么解决“只读代码调用未知地址函数”？引入一层 **可写的数据跳转表 GOT（Global Offset Table）** + **只读的代码跳板
PLT（Procedure Linkage Table）**：

- `.text` 里写死调用只读的 `printf@plt`；
- `printf@plt` 执行一条间接跳转 `jmp QWORD PTR [printf@got.plt]`；
- 运行时动态链接器只需修改可写的 `.got.plt` 里的那个 8 字节指针即可！

### 4.1 重要现实：为什么现代 Ubuntu 24.04 默认看的是 `BIND_NOW`（立即绑定）？

先看一眼我们刚才默认编译的 `/tmp/w04/app`：

```bash
readelf -d /tmp/w04/app | grep -E "NEEDED|BIND_NOW|FLAGS"
```

输出：

```text
 0x0000000000000001 (NEEDED)             Shared library: [libc.so.6]
 0x000000000000001e (FLAGS)              BIND_NOW
 0x000000006ffffffb (FLAGS_1)            Flags: NOW PIE
```

**Ubuntu 24.04 的 GCC 为了安全默认启用了 Full RELRO（`BIND_NOW`）立即绑定策略**：

- 程序刚启动时，`ld-linux.so` 就把所有外部函数的真实地址一次性填进 `.got`，然后立刻调用 `mprotect` 把 `.got` 所在页改成
  **只读**（见前面 `readelf -l` 里的 `GNU_RELRO` 段），彻底杜绝黑客在运行期篡改 GOT 劫持控制流！

### 4.2 动手实验 5：显式开启 `-Wl,-z,lazy`，用 GDB 亲眼拍下 GOT 在首次调用后被改写！

为了亲眼见证经典的 **PLT/GOT 延迟绑定** 过程，我们用 `-Wl,-z,lazy` 关闭立即绑定，然后用 GDB 在第 1 次 `printf` 之前和之后各看一眼
`printf@got.plt` 内存里存的地址：

```bash
gcc-14 -std=c23 -g -Wl,-z,lazy \
    labs/lab02_craft_utils/exercises/w04_elf_lab/main.c \
    labs/lab02_craft_utils/exercises/w04_elf_lab/calc.c \
    -o /tmp/w04/app_lazy

# 先反汇编看看 .plt 和 .plt.sec 的跳板指令
objdump -d -M intel -j .plt -j .plt.sec /tmp/w04/app_lazy

# 用 GDB 批处理在两次 printf 处下断点（main.c 第 10 行是注释，两次 printf 分别在第 11、12 行），打印 printf@got.plt 的值！
gdb -batch \
  -ex "b main.c:11" \
  -ex "b main.c:12" \
  -ex "run" \
  -ex "echo --- 第 1 次 printf 之前 (GOT 初始值) ---\n" \
  -ex "x/gx &'printf@got.plt'" \
  -ex "c" \
  -ex "echo --- 第 1 次 printf 之后 (GOT 已被动态链接器改写!) ---\n" \
  -ex "x/gx &'printf@got.plt'" \
  -ex "x/i *(void**)&'printf@got.plt'" \
  /tmp/w04/app_lazy
```

你会亲眼看到这个震撼的对比（地址前半段在 GDB 禁用 ASLR 后通常固定为 `0x55555555...`）：

```text
Breakpoint 1, main () at main.c:11
--- 第 1 次 printf 之前 (GOT 初始值) ---
0x555555558000 <printf@got.plt>:  0x0000555555555030   <-- 指向程序自己的 .plt 解析跳板！
[1st call] banner=craft-elf-lab magic=0x11223344 sum=17

Breakpoint 2, main () at main.c:12
--- 第 1 次 printf 之后 (GOT 已被动态链接器改写!) ---
0x555555558000 <printf@got.plt>:  0x00007ffff7c60100   <-- 已经被覆写为 libc 的真实地址！
   0x7ffff7c60100 <__printf>:     endbr64
```

**完整链路一目了然**：

1. 首次调用 `printf`：`call printf@plt` -> `jmp *[0x555555558000]` -> 跳到 `.plt` 跳板 `0x555555555030` -> 压入重定位索引
   `0` 并跳进 `_dl_runtime_resolve` -> 在 `libc.so.6` 中找到 `__printf` 地址 `0x7ffff7c60100` -> **覆写
   `0x555555558000`** -> 跳转执行 `__printf`。
2. 第二次及之后调用 `printf`：`call printf@plt` -> `jmp *[0x555555558000]` -> **直接一跳命中
   `0x7ffff7c60100 <__printf>`**，再也不经过动态链接器！

---

## 5. 本节常用诊断工具速查与清理

以后遇到任何编译/链接/找不到库/符号冲突故障，直接按这套组合拳定位：

| 你遇到的症状                           | 第一时间敲的命令                                               | 你要盯哪一栏                                                                          |
|:---------------------------------------|:---------------------------------------------------------------|:--------------------------------------------------------------------------------------|
| `undefined reference to 'foo'`         | `nm -g libxxx.a \| grep foo` / `nm -u a.o`                     | 看 `foo` 是 `T`（全局导出）还是 `t`（被 `static` 隐藏了），以及库是否放到了调用者后面 |
| `multiple definition of 'bar'`         | `nm -g *.o \| grep bar`                                        | 看哪两个 `.o` 同时导出了大写 `T`/`D`/`B` 的 `bar`（多半是头文件里误写了定义）         |
| `error while loading shared libraries` | `ldd ./app` 与 `readelf -d ./app \| grep -E 'NEEDED\|RUNPATH'` | 看缺哪个 `.so`、`RUNPATH` 是否正确指向库目录                                          |
| 想看运行时到底加载了哪份 `.so`         | `LD_DEBUG=libs ./app 2>&1 \| head -n 40`                       | 看 `ld-linux.so` 逐条尝试搜索目录的完整日志                                           |
| 怀疑代码大小或 `.bss` 异常膨胀         | `readelf -S -W ./app` 与 `readelf -l -W ./app`                 | 核对 `.text`/`.data`/`.bss` 大小及 `FileSiz` vs `MemSiz`                              |

清理本节临时文件：

```bash
rm -rf /tmp/w04
```

---

**上一节**：[第 03 周（下）：Modern C23 核心特性与工程防错](week03_modern_c23_core.md) ·
**下一节**：[第 05 周：Modern CMake 与 Sanitizers 实战猎虫](week05_modern_cmake_and_sanitizers.md)

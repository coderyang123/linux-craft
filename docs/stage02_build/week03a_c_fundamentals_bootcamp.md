# 阶段二（第三周·上）：C 语言底层心智补基——内存、指针、生命周期与多文件模型

> **为什么要先补这一课？（建议作为进入 Modern C23 前的独立预备周）**
> 很多同学在学校或入门课里学过 C 的基本语法（变量、`if/for`、函数、简单指针），但一写 Linux 工程代码就会卡壳：为什么传个指针进去
> `malloc` 外面还是空的？为什么数组传进函数 `sizeof` 就不对了？为什么头文件的变量一被两个 `.c` 包含就报
> `multiple definition`？
> 本节不重复讲 `if/else` 和 `for` 循环，而是专门补齐 **C 语言真正对应机器底层的 8 块核心拼图**。每一节都配了
> **仓库里已经准备好的可运行实验**，请边敲、边看输出、边故意改错。（注：Ubuntu 24.04 默认 `gcc` 为 13.3，不支持完整 `-std=c23` 和
> `<stdckdint.h>`，以下全部命令显式使用 `gcc-14`。）

---

## 1. 一切皆字节与地址：重新认识变量与指针

把整个进程能访问的内存想象成一个巨大的、按字节编号的一维数组 `uint8_t RAM[...]`：

- **地址（Address）** 就是这个大数组的下标（在 64 位 Linux 上是一个 8 字节无符号整数）。
- **变量** 只是编译器帮你记住的一段连续字节的“名字 + 起始地址 + 长度 + 解释方式”。
- **指针（Pointer）** 本身也是一个普通变量（在 64 位系统固定占 **8 字节**），只不过它里面存的数值是“另一个变量的起始地址”。

### 1.1 既然所有指针都只存一个 8 字节地址，为什么指针还要区分 `int *`、`char *`、`uint8_t *`？

指针的类型决定了编译器做两件事时的规则：

1. **解引用 `*p` 时读/写多少字节、怎么解释**：`*(uint32_t *)p` 一次读 4 字节拼成一个 32 位整数；`*(uint8_t *)p` 只读 1 字节。
2. **指针算术 `p + 1` 的步长（Stride）**：`p + 1` **不是地址加 1**，而是地址加 `sizeof(*p)`！

> **立即动手：运行实验 1**
> 源码位于 [01_bytes_and_pointers.c](../../labs/lab02_craft_utils/exercises/w03a_c_bootcamp/01_bytes_and_pointers.c)
> ，在仓库根目录编译并运行：
> ```bash
> gcc-14 -std=c23 -Wall -Wextra -pedantic -g \
>     labs/lab02_craft_utils/exercises/w03a_c_bootcamp/01_bytes_and_pointers.c \
>     -o /tmp/w03a_01 && /tmp/w03a_01
> ```

你会看到类似下面的真实输出（具体十六进制栈地址每次运行会因 ASLR 随机变化，但相对偏移完全一致）：

```text
=== 1. 小端序 (Little-Endian) 字节视图 ===
变量 x 的值 = 0x12345678，首地址 = 0x7ffc1d5a4444，大小 = 4 字节
  地址 0x7ffc1d5a4444 (+0) : 0x78
  地址 0x7ffc1d5a4445 (+1) : 0x56
  地址 0x7ffc1d5a4446 (+2) : 0x34
  地址 0x7ffc1d5a4447 (+3) : 0x12

=== 2. 指针步长 (Pointer Stride): 为什么 p + 1 不是加 1 字节 ===
p_i32     = 0x7ffc1d5a447c, p_i32 + 1 = 0x7ffc1d5a4480 (差值 = 4 字节, sizeof(int32_t) = 4)
p_u8      = 0x7ffc1d5a447c, p_u8  + 1 = 0x7ffc1d5a447d (差值 = 1 字节, sizeof(uint8_t) = 1)
```

**逐行读懂你刚刚看到的现象**：

1. **小端序（Little-Endian）**：在 x86-64 / ARM64 Linux 上，整数 `0x12345678` 的 **最低有效字节 `0x78` 存在最低地址（`+0`）**
   ，最高有效字节 `0x12` 存在最高地址（`+3`）。以后写网络协议（大端序）或看 GDB 内存 dump 时，这就是你不会看反字节序的底气。
2. **为什么绝不能对 `void *` 做 `p + 1`**：`void` 是“不完整类型”，没有确定的 `sizeof(void)`，所以 ISO C 标准禁止对 `void *`
   做指针算术（开启 `-pedantic` 直接报错）。在写泛型内存容器（比如 `lab02` 的 `craft_vec_t`）时，凡是要按字节跳偏移，必须用
   **`uint8_t *`**（因为 `sizeof(uint8_t) == 1`，`bytes + index * elem_size` 精确按字节移动）。

### 1.2 `const` 到底锁住了谁？——记住“从右往左读声明”

很多 C 学习者总记混 `const char *p` 和 `char *const p`。最稳的办法不是死背口诀，而是 **以 `*`
为界，从变量名出发从右往左读**：

| 声明                  | 从右往左直译                               | 能改 `*p`（目标内容）吗？ | 能改 `p`（指向别处）吗？ | 工程常见场景                                         |
|:----------------------|:-------------------------------------------|:-------------------------:|:------------------------:|:-----------------------------------------------------|
| `const char *p`       | `p` 是一个指针，指向 `const char`          |           不能            |           可以           | **90% 的只读函数参数**（如 `strlen(const char *s)`） |
| `char *const p`       | `p` 是一个 `const` 指针，指向 `char`       |           可以            |           不能           | 固定绑定某块缓冲区的句柄指针                         |
| `const char *const p` | `p` 是一个 `const` 指针，指向 `const char` |           不能            |           不能           | 全局只读字符串常量指针                               |

**动手验证**：打开 `01_bytes_and_pointers.c`，把第 40 行 `/* *ptr_to_const = 'Z'; */` 或第 44 行 `/* const_ptr = &b; */`
的注释去掉再编译，亲眼看 GCC 报 `assignment of read-only location` / `assignment of read-only variable`，然后再还原。

---

## 2. 值传递与二级指针（`T **`）：为什么传指针进去有时还是改不了？

这是 C 工程里最常踩的坑之一。核心铁律只有一句话：

> **C 语言里永远只有“值传递（Pass-by-Value）”。函数拿到的永远是实参的一份拷贝。**

- 想在函数里修改调用方的 `int x`，调用方必须把 `x` 的地址（`&x`，类型 `int *`）传进去，函数通过 `*px = ...` 改写原内存。
- 同理：**想在函数里修改调用方手里的一个指针变量 `char *buf` 本身（比如让 `buf` 指向新 `malloc`/`realloc` 出来的地址），调用方必须把
  `buf` 的地址（`&buf`，类型 `char **`）传进去！**

```text
调用方栈帧 (main)                       被调函数栈帧 (good_alloc)
+------------------------+              +-------------------------+
| buf: nullptr           | <────────────| out: &buf (char **)     |
| (地址: 0x7ffe...6f8)   |              +-------------------------+
+------------------------+              函数内执行 *out = mem 后：
            │                           直接改写了 0x7ffe...6f8 处的值，
            ▼                           让 main 里的 buf 指向堆内存 mem！
   [堆区 mem: "AAAAAAA"]
```

如果只传一级指针 `broken_alloc(char *p)`，形参 `p` 只是 `buf` 的拷贝，函数里改 `p = mem` 只改了形参副本，函数返回后 `main`
里的 `buf` 纹丝不动（甚至把刚 `malloc` 的内存直接泄漏了！）。

---

## 3. 数组不是指针！彻底搞懂“数组退化”与 C 字符串

初学者常把“数组”和“指针”混为一谈，其实在编译器眼中它们是 **完全不同的类型**：

- `int nums[5]` 的类型是“含 5 个 `int` 的数组”，总大小 **`sizeof(nums) == 20`**。
- `int *p` 的类型是“指向 `int` 的指针”，总大小 **`sizeof(p) == 8`**（64 位）。

那为什么很多时候它们表现得很像？因为 C 有一条隐式规则—— **数组退化（Array Decay）**：

- 在绝大多数表达式里（包括 **作为函数实参传递**时），数组名 `nums` 会自动退化为指向首元素的指针 `&nums[0]`（类型 `int *`），
  **数组长度信息就此彻底丢失**！
- **常见不退化的例外情况（Array Decay Exceptions）**：
    1. `sizeof(nums)` —— 得到整个数组的字节数 `20`。
    2. `&nums` —— 得到的是“指向整个长度为 5 的数组的指针”，类型是 `int (*)[5]`，所以 `&nums + 1` 会一口气跳过 **20 字节**
       ，而不是 4 字节！
    3. `alignof(nums)` —— 取整个数组的元素对齐要求。
    4. C23 `typeof(nums)`（及 `typeof_unqual(nums)`）—— 保留完整的数组类型 `int[5]`（不会退化为 `int *`）。
       （此外，字符串字面量用于初始化字符数组如 `char s[] = "hi";` 也不发生退化。）
- 因此，函数参数写成 `int sum(int arr[])` 只是语法糖，编译器直接把它当成 `int sum(int *arr)`。**所以 C 函数只要接收数组，几乎必须成对传
  `(const T *arr, size_t len)`！**

### C 字符串的两副面孔

C 没有原生 `String` 类型，所谓 C 字符串只是“以字节 `0x00`（即 `'\0'`）结尾的一串连续 `char`”：

1. `const char *lit = "hello";`：`lit` 本身是一个 8 字节指针，指向 ELF 只读段 `.rodata` 里的 `"hello\0"`。试图执行
   `lit[0] = 'H'` 会立刻触发硬件保护崩溃（`SIGSEGV`）。
2. `char buf[] = "hello";`：在栈上开辟一个 **6 字节**的可写数组并拷贝 `'h','e','l','l','o','\0'`。注意：**`strlen(buf)` 是
   5（不含 `'\0'`），`sizeof(buf)` 是 6（含 `'\0'`）！** 申请堆内存拷贝字符串时，永远要分配 `strlen(s) + 1` 字节——漏掉那 1
   字节就是经典的 Off-by-One 堆越界。

> **立即动手：运行实验 2**
>
> 源码位于 [02_double_ptr_and_array_decay.c](../../labs/lab02_craft_utils/exercises/w03a_c_bootcamp/02_double_ptr_and_array_decay.c)：
> ```bash
> gcc-14 -std=c23 -Wall -Wextra -pedantic -g \
>     labs/lab02_craft_utils/exercises/w03a_c_bootcamp/02_double_ptr_and_array_decay.c \
>     -o /tmp/w03a_02 && /tmp/w03a_02
> ```

重点观察真实输出里的 3 组对照：

```text
=== 1. 一级指针 vs 二级指针 ===
调用前 buf = (nil) (&buf = 0x7ffe9903f6f8)
  [broken_alloc 内部] 局部形参 p 改为 0x6430836266b0（但马上丢弃，这里手动 free 防泄漏）
broken_alloc 后 buf = (nil)（依然是空指针！）
good_alloc   后 buf = 0x6430836266b0, 内容 = "AAAAAAA"

=== 2. 数组退化 (Array Decay) ===
[main 内部] sizeof(nums) = 20, 元素个数 = 5
  &nums[0] = 0x7ffe9903f710, (&nums[0] + 1) = 0x7ffe9903f714 (步长 4B = sizeof(int))
  &nums    = 0x7ffe9903f710, (&nums    + 1) = 0x7ffe9903f724 (步长 20B = sizeof(int[5]))
  [sum_array 内部] sizeof(arr) = 8（这是指针大小，不是数组大小！）
  sum = 15

=== 3. 字符串字面量 (.rodata) vs 栈字符数组 ===
lit      = "hello" (strlen=5, sizeof(lit)=8 [指针大小])
writable = "Hello" (strlen=5, sizeof(writable)=6 [含尾部 '\0'])
```

---

## 4. 内存四区、生命周期与动态内存的 5 个致命陷阱

写 C 代码最核心的问题永远是： **“这块内存住在哪里？什么时候生，什么时候死？归谁释放？”**

| 存储期         | 所在区域                                                         | 典型变量                                   | 生命周期                                        | 常见坑                                                                                   |
|:---------------|:-----------------------------------------------------------------|:-------------------------------------------|:------------------------------------------------|:-----------------------------------------------------------------------------------------|
| **静态存储期** | `.data`（非零初值）<br>`.bss`（零初值）<br>`.rodata`（只读常量） | 全局变量、`static` 局部变量、字符串字面量  | 进程启动到进程退出                              | 误改 `.rodata` 字面量导致 `SIGSEGV`；多线程共享全局状态产生数据竞争                      |
| **自动存储期** | 栈区（Stack）                                                    | 普通局部变量、函数形参                     | 进入作用域创建，离开作用域/函数返回**立刻失效** | **返回局部数组/变量的地址**（悬垂指针 Dangling Pointer）；在栈上开几 MB 大数组导致栈溢出 |
| **动态存储期** | 堆区（Heap）                                                     | `malloc` / `calloc` / `realloc` 申请的内存 | 直到显式调用 `free`                             | 内存泄漏、UAF（释放后使用）、Double-Free、`realloc` 丢指针                               |

### 4.1 亲眼看一眼真实进程地址空间 + 结构体 Padding

在讲完理论后，马上运行仓库里的实验 3，同时验证两个底层事实：

1. `.text` / `.rodata` / `.data` / `.bss` / Heap / Stack 在 Linux 进程虚拟地址空间里的真实先后顺序；
2. 结构体成员仅仅换了一下定义顺序，为什么 `sizeof` 从 **24 字节直接暴降到 16 字节**？

> **立即动手：运行实验 3**
>
> 源码位于 [03_memory_regions_and_padding.c](../../labs/lab02_craft_utils/exercises/w03a_c_bootcamp/03_memory_regions_and_padding.c)：
> ```bash
> gcc-14 -std=c23 -Wall -Wextra -pedantic -g \
>     labs/lab02_craft_utils/exercises/w03a_c_bootcamp/03_memory_regions_and_padding.c \
>     -o /tmp/w03a_03 && /tmp/w03a_03
> ```

真实输出示例：

```text
=== 1. 亲眼观察 Linux 进程虚拟地址空间分布（从低地址到高地址） ===
代码段 .text   (&main)       : 0x62cb5ddfb1c9
只读段 .rodata (G_LIT)       : 0x62cb5ddfc008
数据段 .data   (&g_init_var) : 0x62cb5ddfe010
零值段 .bss    (&g_zero_var) : 0x62cb5ddfe018
堆区   Heap    (heap_var)    : 0x62cb8de592a0
栈区   Stack   (&stack_var)  : 0x7ffde756512c

=== 2. 结构体内存对齐与 Padding 实测 ===
struct LooseLayout   : sizeof = 24, alignof = 8 | offset(a)=0, offset(b)=8, offset(c)=16
struct CompactLayout : sizeof = 16, alignof = 8 | offset(b)=0, offset(a)=8, offset(c)=9
```

**看懂结构体对齐的 2 条铁律**：

1. **成员自身对齐**：每个成员的起始偏移量必须是其自身对齐值（通常是 `sizeof(成员)`）的整数倍。所以 `LooseLayout` 里
   `uint8_t a` 在偏移 `0`，接下来的 `uint64_t b` 必须对齐到 `8`，编译器在 `1..7` 悄悄塞了 **7 字节垃圾填充（Padding）**。
2. **整体大小对齐**：整个结构体的 `sizeof` 必须是其 **最大成员对齐值**（这里是 `8`）的整数倍，这样结构体数组里下一个元素的
   `b` 依然能落在 8 字节边界上！因此 `LooseLayout` 末尾的 `uint8_t c`（偏移 `16`）后面又被补了 **7 字节**，总计 `24` 字节。
3. **工程好习惯**：定义结构体时，按成员对齐大小 **从大到小**排列（8 字节 -> 4 字节 -> 2 字节 -> 1 字节），往往能白捡 20%~35%
   的内存和 CPU 缓存带宽！

### 4.2 堆内存管理的 5 个致命坑（你在 `lab02` 会全部碰到）

1. **绝不直接写 `p = realloc(p, new_size);`**
   如果系统内存不足，`realloc` 返回 `nullptr`，但 **原来的内存块并没有被释放**！直接覆盖 `p`
   会让你彻底丢失原指针，造成无法回收的内存泄漏。正确写法永远是：
   ```c
   auto grown = (char *)realloc(s->data, new_cap);
   if (grown == nullptr) {
       return CRAFT_ERR_NOMEM; /* 原 s->data 依然完好，调用方可安全 free */
   }
   s->data = grown;
   ```
2. **绝不调用 `realloc(ptr, 0)`**：在 ISO C23 标准里，传 `0` 给 `realloc` 已经是 **未定义行为（UB）**。需要清空或缩为 0 时请显式
   `free(ptr); ptr = nullptr;`。
3. **释放后立刻置空（`free(p); p = nullptr;`）**：因为 `free(nullptr)` 在 C
   标准里保证是安全无操作的，释放后立即置空就能让你的析构函数天然幂等，避免同一指针被重复释放（Double-Free）及后续悬垂使用。
4. **分配前先防整数溢出（使用 C23 `<stdckdint.h>`）**：
    - 错误写法：`if (s->len + n + 1 > SIZE_MAX)` —— **永远为假！** 无符号数溢出后会绕回一个很小的数，导致 `malloc`
      分配出极小的块，紧接着 `memcpy` 触发严重堆溢出漏洞。
    - 正确写法：直接用 Modern C23 标准头文件 `<stdckdint.h>` 的 **`ckd_add` / `ckd_mul`**（溢出返回 `true`，安全时写入结果并返回
      `false`）：
      ```c
      #include <stdckdint.h>
 
      size_t total_bytes = 0;
      if (ckd_mul(&total_bytes, count, elem_size)) {
          return CRAFT_ERR_OVERFLOW;
      }
      ```
5. **牢记 `malloc` 不清零，`calloc` 会清零**：刚 `malloc` 出来的内存里全是历史残留的脏字节；如果你马上要把它当字符串用，必须确保写入
   `'\0'`。

---

## 5. 头文件（`.h`）vs 源文件（`.c`）与 `static` 的双重含义

这一节是打通第 4 周（GCC 编译与 ELF 链接）最关键的桥梁。绝大多数初学者对头文件有根本性误解，请把下面这幅模型刻进脑子里：

### 5.1 编译器眼里没有“项目”，只有“单个翻译单元”

当你写了一个包含 `a.c`、`b.c` 和 `common.h` 的工程：

- **第 1 步（编译）**：编译器 **完全独立地**分别编译 `a.c` -> `a.o`，以及 `b.c` -> `b.o`。编译 `a.c` 时，预处理器只是机械地把
  `#include "common.h"` 的文本原样复制粘贴进 `a.c`，编译器 **根本看不到 `b.c` 里的任何一行代码**！
- **第 2 步（链接）**：链接器（`ld`）把 `a.o` 和 `b.o` 拼在一起。它看到 `a.o` 说“我要找叫 `foo` 的函数”，再去 `b.o` 里找叫
  `foo` 的实体把地址填上。

由此直接推导出两条工程铁律：

1. **声明（Declaration）放 `.h`，定义（Definition）放 `.c`**
    - **声明**只是告诉编译器“有个东西长这样，别报错”（不生成实体代码/数据）：如函数原型 `int calc_add(int a, int b);`、
      `extern int g_magic;`、`typedef struct ...`。
    - **定义**会真正分配内存或生成机器码：如 `int g_magic = 42;`、函数体 `int calc_add(...) { ... }`。
    - **经典误区：Include Guard (`#ifndef FOO_H ... #endif`) 能防止多文件重复定义吗？**
      **不能！** Include Guard 只能防止 **同一个 `.c` 文件**里直接/间接把同一个 `.h` 展开两次。如果你在 `common.h` 里写了
      `int counter = 0;` 并被 `a.c` 和 `b.c` 同时 `#include`，那么 `a.o` 和 `b.o` 里各有一份全局符号 `counter`，链接时照样立刻炸
      `multiple definition of 'counter'`！

2. **`static` 在 C 里有两个完全不同的意思**
    - **写在函数内部（修饰局部变量）**：改变 **生命周期**（从栈搬到 `.data`/`.bss`，函数返回后值保留，作用域仍限于函数内）。
    - **写在函数外部（修饰全局函数或全局变量）**：改变 **链接可见性（Internal Linkage）**——告诉链接器“这个函数/变量是本 `.c`
      文件私有的，不要导出给别的 `.o` 文件”！
    - 这就是 C 语言实现**模块封装（类似 Java/C++ 的 `private`）**的核心手段：所有不打算对外暴露的辅助函数，一律加 `static`！第
      4 周用 `nm` 工具时，你会亲眼看到非 `static` 函数是全局符号 `T`，`static` 函数是局部符号 `t`。

---

## 6. 工程必备语法补漏：定宽整数、安全宏与变参 `va_list`

在进入 Modern C23 和 `lab02` 前，最后补齐 3 个几乎每个 Linux C 工程都会立刻用到、但入门课常略过的机制：

### 6.1 为什么系统编程要用 `<stdint.h>` 和 `size_t`？

- `int` / `long` 在不同平台宽度不固定（例如 Windows x64 上 `long` 是 4 字节，Linux x64 上 `long` 是 8 字节）。
- 凡涉及 **协议字段、文件格式、精确位宽**，一律使用定宽类型：`uint8_t`、`int32_t`、`uint64_t`。
- 凡涉及 **数组下标、字节长度、对象大小**，一律使用 `size_t`（无符号，在 64 位 Linux 上是 8 字节），用 `printf("%zu", len)`
  打印；涉及 **指针相减**的结果用 `ptrdiff_t`（`%td`）。
- **警惕有符号 vs 无符号溢出**：无符号数溢出是标准定义的模 $2^N$ 回绕；而 **有符号整数溢出（如 `INT32_MAX + 1`
  ）是未定义行为（UB）**，开 `-O2` 优化时编译器可能直接把你的边界检查删掉！

### 6.2 编写安全 C 宏的 3 条保命规则

宏只是预处理阶段的 **纯文本替换**，不懂语法也不懂类型：

1. **每个参数和整个表达式都要加括号**：`#define SQUARE(x) ((x) * (x))`，否则 `SQUARE(1 + 2)` 会被替换成
   `1 + 2 * 1 + 2 == 5`！
2. **警惕多次求值**：`SQUARE(i++)` 会展开成 `((i++) * (i++))`，触发未定义行为！能用 `static inline` 函数解决的逻辑不要硬写宏。
3. **多语句宏必须用 `do { ... } while (false)` 包裹**：
   如果一个宏展开成两条语句 `stmt1; stmt2;`，当调用者写成 `if (cond) MY_MACRO(); else ...` 时，分号和 `else`
   会导致语法直接报错甚至逻辑错乱；包进 `do { stmt1; stmt2; } while (false)`（注意末尾 **不带**分号）就能让宏像一条普通语句一样安全使用。

### 6.3 变参函数 `va_list` 与 `va_copy`（为 `lab02` 提前排雷）

在 `lab02` 中你会实现类似 `printf` 的函数：

- `craft_str_append_fmt(craft_str_t *s, const char *fmt, ...)`
- `craft_log_write(..., const char *fmt, ...)`

标准库 `<stdarg.h>` 提供了一套遍历 `...` 可变参数的机制（Modern C23 中 `va_start` 只需传入 `args` 一个参数）：

```c
va_list args;
va_start(args);          /* 1. 从最后一个具名参数之后开始读取变参 */
/* 使用 vfprintf(out, fmt, args) 或 vsnprintf(..., args) */
va_end(args);            /* 2. 必须在所有返回路径配对清理 */
```

**最容易踩爆的 Linux x86-64 陷阱**：
如果你需要 **两次**遍历同一组变参（比如 `craft_str_append_fmt` 里先调用 `vsnprintf(nullptr, 0, fmt, ...)` 测长度，扩容后再调用
`vsnprintf(buf, ..., fmt, ...)` 真正写入）， **绝对不能把同一个 `args` 直接传给 `vsnprintf` 两次**！因为在 x86-64 System V
ABI 下 `va_list` 内部维护着读取游标，第一次调用后游标已经被消耗掉了，第二次直接复用会读到垃圾内存或段错误！
正确做法是用 **`va_copy(args_copy, args)`** 克隆一份专门拿去测长度，测完 `va_end(args_copy)`，再把完好无损的原始 `args`
拿去第二次真正写入。

---

## 7. 本节通关检查点（动手做完再进下一节）

在进入 [week03_modern_c23_core.md](week03_modern_c23_core.md) 之前，请务必亲手完成以下 4 个微型检验（总共约 15 分钟）：

1. **跑完 3 个实验并解释输出**：确保 `01_bytes_and_pointers.c`、`02_double_ptr_and_array_decay.c`、
   `03_memory_regions_and_padding.c` 均已在本地编译运行。
2. **亲手触发一次只读段崩溃**：在 `/tmp` 下写一个 5 行程序，定义 `char *p = (char *)"hello"; p[0] = 'H';`（故意强转去掉
   `const`），编译运行，亲眼看看内核送你的 `Segmentation fault (core dumped)`。
3. **心算结构体大小再验证**：不运行代码，先在纸上算出下面结构体的 `sizeof` 和每个成员的 `offsetof`，再写进
   `03_memory_regions_and_padding.c` 验证：
   ```c
   struct Quiz { char a; int b; char c; double d; short e; };
   ```
   然后重排成员顺序让它尽可能小，看你能省下多少字节？
4. **自问自答**（答不上来就回看第 5 节）：
    - 为什么头文件里加了 `#ifndef ... #define ... #endif`，在头文件里写 `int g_x = 1;` 依然会导致链接报错？
    - 函数内部 `static int n = 0;` 和文件顶层 `static int n = 0;` 分别改变了什么？

<details>
<summary>参考提示 / 答案</summary>

- **第 3 题 `struct Quiz` 内存布局（x86-64 System V ABI）**：
    - 原顺序 `{ char a; int b; char c; double d; short e; }`：`offset(a)=0`（1B + 3B 填充）-> `offset(b)=4`（4B）->
      `offset(c)=8`（1B + 7B 填充）-> `offset(d)=16`（8B）-> `offset(e)=24`（2B + 6B 末尾填充对齐到 `alignof=8`）。总计
      **`sizeof == 32` 字节**。
    - 按对齐从大到小重排 `{ double d; int b; short e; char a; char c; }`：`offset(d)=0` -> `offset(b)=8` ->
      `offset(e)=12` -> `offset(a)=14` -> `offset(c)=15`。总计 **`sizeof == 16` 字节**，直接省下 **16 字节（50%）**！
- **第 4 题（头文件 Include Guard 与 `static` 双重含义）**：
    - `#ifndef ... #endif` 只在**单个翻译单元**的预处理阶段防重复展开；两个 `.c` 各自 `#include` 后都会生成一份全局强符号
      `g_x`（`D`），链接阶段合并 `.o` 时触发 `multiple definition of 'g_x'`。
    - 函数内部 `static int n = 0;` 改变的是**存储期/生命周期**（从栈移到 `.bss`/`.data`，跨调用保留值，但作用域仍限函数内）；文件顶层
      `static int n = 0;` 改变的是**链接可见性**（内部链接 Internal Linkage，仅本 `.c` 可见，符号表中为小写 `d`/`b`/`t`）。

</details>

清理临时二进制：

```bash
rm -f /tmp/w03a_01 /tmp/w03a_02 /tmp/w03a_03
```

---

**下一节**：[第 03 周（下）：Modern C23 核心特性与工程防错](week03_modern_c23_core.md)

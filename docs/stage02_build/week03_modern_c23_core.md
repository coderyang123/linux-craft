# 阶段二（第三周·下）：Modern C23 核心语言与工程防错

> **先修前提**：请先完成 [第 03 周（上）：C 语言底层心智补基](week03a_c_fundamentals_bootcamp.md)（建议作为独立预备周）。
> **本节定位**：全篇严格以 **ISO C23 (`-std=c23 -Wall -Wextra -pedantic`)** 为唯一标准（对应实验目录
> `exercises/w03b_modern_c23/`，与 `w03a` 对称命名），直接掌握现代 C
> 的类型系统、编译期常量、属性契约、安全溢出算术、泛型宏与内存布局工具，把原本运行时才会爆发的内存与类型错误尽量拦在编译阶段。
> **工具链提示**：Ubuntu 24.04 默认 `gcc` 为 13.3，仅支持 `-std=c2x` 且缺少 `<stdckdint.h>`；请务必使用 **`gcc-14`**（或
> Clang 19+）。

---

## 1. 先跑起来：一站式体验 Modern C23 核心代码

本节的核心特性集中在完整可运行的 [c23_tour.c](../../labs/lab02_craft_utils/exercises/w03b_modern_c23/c23_tour.c)
中。先在仓库根目录直接编译运行：

```bash
gcc-14 -std=c23 -Wall -Wextra -pedantic -Werror -g \
    labs/lab02_craft_utils/exercises/w03b_modern_c23/c23_tour.c \
    -o /tmp/w03b_tour && /tmp/w03b_tour
```

真实输出：

```text
=== Modern C23 核心特性一站式验证 ===
AlignedCounter: sizeof=64, alignof=64, hits=0
const-preserving strchr 找到键值: "8080"
ckd_add(INT32_MAX, 1) -> status=1 (1=OVERFLOW)
INSPECT_VALUE(0x11223344u):   (4 bytes): 44 33 22 11
INSPECT_VALUE(const point_t):   (8 bytes): 01 00 00 00 02 00 00 00
packet(len=16, text="Hello Modern C23", sizeof(header)=4)
```

下面逐一拆解这些特性在工程中该怎么用、以及它们各自保护的是什么。

---

## 2. 核心类型、初始化与编译期常量规范

### 2.1 原生关键字：`nullptr`、`bool` 与严格空参 `()`

以下全部是 Modern C23 原生语言关键字， **无需额外头文件**：

- **`nullptr`**：独立类型 `nullptr_t`（定义于 `<stddef.h>`）的空指针常量，指针判空和置空一律使用 `nullptr`。
- **`bool` / `true` / `false`**：原生布尔类型与字面量。
- **空参数列表 `()`**：声明 `void reset();` 或定义 `int main()` 即严格表示“ **不接受任何参数**”，调用时多传参数会在编译期直接报错。

```c
[[nodiscard]] static bool is_valid_ptr(const void *p) {
    return p != nullptr;
}

static void print_banner() {
    puts("=== Modern C23 Ready ===");
}
```

### 2.2 统一零初始化 `{}`

局部标量、数组、结构体、联合体一律在声明时用空花括号 **`{}`** 清零，保证所有成员与填充字节均处于确定的全零状态，彻底杜绝读取未初始化的栈垃圾值：

```c
craft_str_t s = {};          /* data = nullptr, len = 0, cap = 0 */
char scratch[256] = {};      /* 256 字节全部清零 */
uint64_t counter = {};       /* counter = 0 */
```

在函数体内需要重置已有结构体时，同样可以使用复合字面量清零：

```c
*s = (craft_str_t){};
```

### 2.3 定宽枚举 `enum Name : uint8_t` 与编译期断言 `static_assert`

编写错误码、状态机或协议字段时，直接为 `enum` 显式指定底层定宽整数类型（`#include <stdint.h>`），配合单参数
**`static_assert(expr);`** 在编译期零成本锁死结构体和枚举的 ABI 大小：

```c
enum CraftErr : uint8_t {
    CRAFT_OK = 0,
    CRAFT_ERR_INVALID_ARG = 1,
    CRAFT_ERR_NOMEM = 2,
    CRAFT_ERR_OVERFLOW = 3,
};

static_assert(sizeof(enum CraftErr) == 1);
```

### 2.4 编译期常量 `constexpr`、二进制字面量与数字分隔符 `'`

所有编译期常量统一使用 **`constexpr`** 定义，自带严格类型检查与作用域隔离，可直接用于数组长度、`case` 标签和
`static_assert`：

- **头文件（`.h`）的文件作用域**： **必须写 `static constexpr`**，保证内部链接（每个包含该头文件的 `.c` 各自私有），避免多文件链接时触发多重定义。
- **函数块作用域**：直接写 `constexpr`。
- **可读字面量**：位掩码用 `0b` 二进制前缀，大数字和十六进制魔数用单引号 `'` 分隔。

```c
// .h 文件作用域：必须 static constexpr
static constexpr size_t CRAFT_PAGE_SIZE = 4'096;
static constexpr uint8_t CRAFT_PERM_MASK = 0b0000'0111;
static constexpr uint32_t CRAFT_MAGIC = 0xCAFE'BABEu;
static constexpr char ANSI_RESET[] = "\033[0m";

static void demo_buf() {
    // 函数块作用域：直接 constexpr
    constexpr size_t BUF_LEN = 64;
    [[maybe_unused]] char buf[BUF_LEN] = {};
}
```

> **规则提示**：`constexpr` 适用于标量、常量结构体以及字符数组（如 `static constexpr char TAG[] = "ok";`
> ）；若需要定义指向字符串字面量的非空指针常量，请使用 `static const char *const MSG = "ok";`（C23 不允许将非空地址赋给
> `constexpr` 指针）。

### 2.5 安全溢出检查算术 `<stdckdint.h>`

无论有符号整数（溢出会触发 UB）还是无符号整数（溢出会静默回绕导致堆分配过小），凡涉及可能溢出的加、减、乘运算，统一使用 C23
标准头文件 **`<stdckdint.h>`** 提供的 **`ckd_add`、`ckd_sub`、`ckd_mul`**：

- **返回 `false`**：无溢出，精确结果已写入第一个输出指针参数；
- **返回 `true`**：发生了溢出，立刻拦截并返回错误码。

```c
#include <stdckdint.h>
#include <stddef.h>
#include <stdint.h>

[[nodiscard]] static bool safe_mul_size(size_t count, size_t elem_size, size_t *out) {
    return !ckd_mul(out, count, elem_size);
}

[[nodiscard]] static bool safe_add_i32(int32_t a, int32_t b, int32_t *out) {
    return !ckd_add(out, a, b);
}
```

---

## 3. 编译器契约：标准属性 `[[...]]`、未命名形参与 `const` 传递

### 3.1 标准属性与未命名形参

使用 ISO C23 标准双中括号属性直接向编译器声明接口契约：

- **`[[nodiscard]]`**：标注返回错误码或堆指针的函数。若调用方忘记检查返回值，编译器立即告警（开启 `-Werror` 直接阻断构建）。
- **`[[maybe_unused]]`**：标注在某些构建配置或待实现的骨架函数中暂未使用的变量、参数或静态辅助函数。
- **`[[fallthrough]];`**：在 `switch` 中有意不写 `break` 贯穿到下一个 `case` 时显式声明，避免误报。
- **未命名形参**：回调函数签名必须接收某个参数但函数体完全不需要它时，直接省略参数名：
  ```c
  [[maybe_unused]] static void on_tick(int) {
      // 参数名省略，零告警、零多余代码
  }
  ```

### 3.2 Const-Preserving 标准库查找函数

在 C23 标准（**WG14 N3020**）与 **glibc 2.43+** 中，`strchr`、`strrchr`、`strstr`、`memchr` 等查找函数会自动保持输入指针的
`const` 限定：

- 传入 **`const char *`** -> 返回 **`const char *`**（试图修改返回值指向的内容会直接编译报错，防止误写只读内存）；
- 传入 **`char *`** -> 返回 **`char *`**。

> **环境差异说明**：const-preserving `strchr` 是 **C 标准库（glibc 2.43+）** 的头文件特性，而非 `gcc-14` 编译器本身的功能。在
> **Ubuntu 24.04 自带的 glibc 2.39** 上，`strchr(kv, '=')` 仍返回 `char *`，因此下文 `*eq = ':'` 的破坏测试在 glibc 2.39
> 下仍能编译通过（运行时会写入 `.rodata` 触发段错误）；需在 **glibc 2.43+** 环境（如 Ubuntu 26.04+ 或新版本工具链）中才能观察到编译期拦截。

```c
const char *kv = "port=8080";
auto eq = strchr(kv, '='); /* eq 自动推导为 const char * */
```

---

## 4. 类型安全泛型容器：`auto` 与 `typeof` / `typeof_unqual`

### 4.1 `auto` 局部类型推导

`auto` 根据右侧初始化表达式自动推导局部变量的完整类型。记住两条简单规则：

1. 每条 `auto` 语句只声明单个变量；
2. 指针直接写 **`auto p = expr;`**（不要写 `auto *p = expr;`）。

```c
auto len = strlen(path);     /* size_t */
auto eq = strchr(kv, '=');   /* const char * */
```

### 4.2 为什么 `craft_vec` 的宏要写成 `(typeof_unqual(val)[1]){ (val) }`？

在 `labs/lab02_craft_utils/include/craft_utils/vec.h` 中，底层函数
`craft_vec_push_sized(v, const void *elem, size_t elem_size)` 通过 `const void *` 拷贝原始字节。如果调用方每次都裸调底层函数，有两个明显痛点：

1. **不能直接传字面量或表达式**：`42` 和 `i * 2` 没有内存地址，不能写 `&42`；
2. **容易传错元素字节宽度**：需要手动传 `sizeof(...)`，一旦写错会破坏内存。

为了同时实现 **支持字面量、支持结构体、支持 `const` 变量、且在编译期自动带出精确 `sizeof(val)`**，C23 提供了类型反射关键字
`typeof` 和 `typeof_unqual`（剥离顶层 `const`/`volatile`）：

```c
#define CRAFT_VEC_PUSH(vec_ptr, val) \
    craft_vec_push_sized((vec_ptr), (typeof_unqual(val)[1]){ (val) }, sizeof(val))
```

拆解这里最精妙的一步：**为什么是单元素数组复合字面量 `(typeof_unqual(val)[1]){ (val) }`，而不是
`&(typeof_unqual(val)){ (val) }`？**

- 当 `val` 是结构体变量（如 `const point_t pt`）时，`(point_t){ pt }` 会被解析为“用整个结构体去初始化第 1 个成员 `x`
  ”，导致编译失败；
- 而 `(point_t[1]){ pt }` 构造的是 **长度为 1 的 `point_t` 数组**，第 0 号元素正好是完整的 `point_t`，再自动退化为
  `point_t *` 传给 `const void *`！
- 这样一来， **标量、字面量、指针、`const` 变量、结构体全部一套写法通吃**，并且 `val` 只被求值一次。

回看 `c23_tour.c` 中的 `INSPECT_VALUE(0x11223344u)` 和 `INSPECT_VALUE(pt)`，正是完全相同的手法。

---

## 5. 内存对齐（`alignas` / `alignof`）与柔性数组成员

### 5.1 `alignas` / `alignof`：控制缓存行边界

CPU 按 **缓存行（Cache Line，x86-64 通常 64 字节）** 加载内存。多线程高频修改的两个独立字段若落在同一个 64
字节缓存行中，会引发**伪共享（False Sharing）**导致吞吐骤降。直接使用 C23 原生关键字 `alignas` / `alignof` 精确控制对齐：

```c
static constexpr size_t CACHE_LINE_SIZE = 64;

struct AlignedCounter {
    alignas(CACHE_LINE_SIZE) uint64_t hits;
    alignas(CACHE_LINE_SIZE) uint64_t misses;
};

static_assert(alignof(struct AlignedCounter) == 64);
static_assert(sizeof(struct AlignedCounter) == 128);
```

> **为什么 `hits` 和 `misses` 两个字段都必须写 `alignas(CACHE_LINE_SIZE)`？**
> 若只在第一个成员 `hits` 上写 `alignas(64)`，紧随其后的 `misses` 会落在偏移 `8` 处，两个字段依然挤在**同一条 64
> 字节缓存行**里，多核并发更新时仍会产生伪共享（`sizeof` 只有 `64`）！在 `misses` 上也加上 `alignas(64)` 后，编译器会在 `hits`
> 后填充 56 字节，使 `misses` 起始偏移为 `64`、`sizeof` 为 `128`，真正做到各自独占缓存行。（注：仓库微实验
> `exercises/w03b_modern_c23/c23_tour.c` 中目前仅对齐了 `hits` 并打印 `sizeof=64`，可对比体会两者的本质区别。）

### 5.2 柔性数组成员（Flexible Array Member, FAM）

针对“固定长度头部 + 变长字节载荷”的对象（如网络报文、KV 数据库 Entry），在结构体末尾声明不指定长度的数组 `[]`，用 **单次
`malloc`** 分配出 100% 连续的内存块，消除二次分配和指针跳转：

```c
typedef struct {
    uint32_t len;
    char text[]; /* 不计入 sizeof(packet_t)，紧贴头部之后 */
} packet_t;

auto p = (packet_t *)malloc(sizeof(packet_t) + n + 1);
```

```text
单次 malloc 得到的连续内存：
+-------------+------------------------------------+
| len (4B)    | text[0]  text[1] ... text[n] ('\0') |
+-------------+------------------------------------+
```

---

## 6. 所有权契约（Ownership Contract）

想写出 ASan 0 泄漏、0 悬垂指针的 C23 系统代码，设计每个 API 时必须明确三件事：

1. **Owned（拥有权）**：调用 `*_init` / `*_create` 后，调用方全权负责在所有退出路径成对调用 `*_free`。
2. **Borrowed（借用视图）**：如 `craft_str_cstr(&s)` 返回的 `const char *` 只是借用内部缓冲区，**绝不能 `free()`**
   ，且容器一旦扩容或释放，该指针立即失效。
3. **幂等析构与安全扩容**：`*_free` 释放堆指针后立即将结构体清零（`*s = (craft_str_t){};`），重复调用安全；扩容绝不写
   `p = realloc(p, n)`，也绝不调用 `realloc(ptr, 0)`（C23 下为 UB）。

---

## 7. 本节动手破坏检验

将 `c23_tour.c` 拷到 `/tmp/c23_play.c`，亲手改 3 处代码验证编译器拦截效果：

```bash
cp labs/lab02_craft_utils/exercises/w03b_modern_c23/c23_tour.c /tmp/c23_play.c
```

1. **验证 `[[nodiscard]]`**：在 `main()` 中加一行不接收返回值的 `safe_add_i32(1, 2, &sum);`，用
   `gcc-14 -std=c23 -Wall -Wextra -pedantic` 编译，观察 GCC 的 `nodiscard` 告警。
2. **验证 const-preserving `strchr`（需 glibc 2.43+）**：在 `auto eq = strchr(kv, '=');` 下方加一行 `*eq = ':';` 重新编译。在
   **glibc 2.43+** 上编译器会直接拦截对 `const char *` 的非法写入；若在 Ubuntu 24.04（**glibc 2.39**）上编译，因 WG14 N3020
   尚未进入 2.39 头文件，`strchr` 仍返回 `char *`，代码可编译通过，但运行会尝试修改 `.rodata` 字面量而触发 `SIGSEGV`。
3. **验证 `static_assert` 布局锁死**：往 `struct AlignedCounter` 里多塞 8 个 `uint64_t` 使其超过 `c23_tour.c` 当前断言的
   64 字节（或按本节修正版超过 128 字节），编译观察 `static_assert` 瞬间报错。

<details>
<summary>参考提示 / 答案</summary>

1. **`[[nodiscard]]`**：触发
   `warning: ignoring return value of 'safe_add_i32', declared with attribute 'nodiscard' [-Wunused-result]`；若加上
   `-Werror` 则直接阻断编译。
2. **const-preserving `strchr`**：glibc 2.43+ 下 `eq` 类型为 `const char *`，`*eq = ':'` 报
   `error: assignment of read-only location '*eq'`；glibc 2.39 下无此宏重载，返回 `char *` 从而漏掉编译期检查（仅在运行期向只读段写入时崩溃）。
3. **`static_assert`**：编译期直接中止并报告 `error: static assertion failed`，零运行时开销即可在 CI 中锁死结构体 ABI 大小。

</details>

验证后清理临时文件：

```bash
rm -f /tmp/w03b_tour /tmp/c23_play.c /tmp/c23_play
```

---

**上一节**：[第 03 周（上）：C 语言底层心智补基](week03a_c_fundamentals_bootcamp.md) ·
**下一节**：[第 04 周：GCC 四阶段编译链、ELF 解剖与动静态链接实战](week04_gcc_compilation_and_elf.md)

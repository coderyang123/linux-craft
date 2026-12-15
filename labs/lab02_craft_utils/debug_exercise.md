# 阶段二实战排错演练：ELF 符号排查、ASan 内存诊断与 UBSan 溢出捕获

> **实验目标**：通过亲手复现并定位 3 类 Linux C/C++ 系统工程中最常见且危害最大的缺陷（ELF
> 符号可见性与链接顺序故障、堆越界与内存泄漏、有符号整数未定义溢出），彻底掌握 `nm`/`readelf`、AddressSanitizer（ASan/LSan）与
> UndefinedBehaviorSanitizer（UBSan）的一线排错工作流。

---

## 实验 1：ELF 符号可见性与 `undefined reference` 链接故障排查

### 场景模拟

很多初学者看到链接器报错 `undefined reference to 'craft_str_from_cstr'` 时往往一头雾水，其实核心原因通常归结为两类：
**符号未导出（被 `static` 隐藏或未参与链接）**，或者 **静态库链接顺序放反**。

### 演练步骤 A：体验静态库从左到右解析顺序陷阱

> **前置条件**：本演练依赖已经实现完成的 `craft_utils`
> 静态库（即已完成 [week06_lab02_design_and_debug.md](../../docs/stage02_build/week06_lab02_design_and_debug.md) 中的
> Milestone 1~5；若你想提前演练，也可以在 `cmake` 时加上 `-DCRAFT_USE_SOLUTIONS=ON` 构建参考实现版 `libcraft_utils.a`）。

先在仓库根目录执行常规 Debug 构建产出非 Sanitizer 版本的 `build/lib/libcraft_utils.a`（若链接的是开启 ASan
的静态库，下方手工链接命令也必须同时附加 `-fsanitize=address,undefined`）：

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target craft_utils -j
```

然后分别执行下面两条手工链接命令：

```bash
# 1. 先单独编译一个调用 craft_utils 的测试文件
cat <<'EOF' > /tmp/link_demo.c
#include <stdio.h>
#include "craft_utils/err.h"

int main() {
    puts(craft_err_str(CRAFT_OK));
    return 0;
}
EOF
gcc -std=c23 -Wall -Wextra -pedantic -I labs/lab02_craft_utils/include -c /tmp/link_demo.c -o /tmp/link_demo.o

# 2. 【故障复现】将静态库放在调用者 .o 之前 -> 链接失败！
gcc build/lib/libcraft_utils.a /tmp/link_demo.o -o /tmp/link_demo
```

**观察报错**：

```text
/usr/bin/ld: /tmp/link_demo.o: in function `main':
link_demo.c:(.text+0x...): undefined reference to `craft_err_str'
collect2: error: ld returned 1 exit status
```

### 根因诊断工具链

```bash
# 查看 /tmp/link_demo.o 的未定义需求符号 (U)
nm -u /tmp/link_demo.o | grep craft_err_str

# 查看静态库 libcraft_utils.a 中导出的全局文本符号 (T) 与内部隐藏符号 (t)
nm build/lib/libcraft_utils.a | grep -E 'craft_err_str|find_long_opt'
```

**输出解读**：

- `U craft_err_str`：`link_demo.o` 需要该符号。
- `T craft_err_str`：`err.c.o` 导出了全局符号 `T`；而 `cli.c.o` 中的 `t find_long_opt` 为小写 `t`（`LOCAL`），对外完全不可见。
- 链接器 `ld` 单遍从左到右扫描静态库 `.a`：当 `libcraft_utils.a` 在前时，此时尚未发现任何未定义符号，链接器直接跳过整个
  `.a`，读到后面 `link_demo.o` 时已找不到 `craft_err_str`！

### 修复验证

```bash
# 【正确顺序】调用者在前，被依赖的静态库在后
gcc /tmp/link_demo.o build/lib/libcraft_utils.a -o /tmp/link_demo && /tmp/link_demo
rm -f /tmp/link_demo.c /tmp/link_demo.o /tmp/link_demo
```

---

## 实验 2：ASan + LSan 捕获堆缓冲区越界与内存泄漏

### 场景模拟

向 `malloc` 分配的堆缓冲区越界写入仅仅 **1 字节**，并在函数返回前对动态字符串 `craft_str_t` 遗漏 `craft_str_free()`
。在普通编译下程序可能“看起来一切正常”甚至运行数小时后才在完全无关的位置随机崩溃；但开启 **ASan + LSan** 后，1 毫秒内即可精准抓获现行。

### 演练步骤

1. 创建故意埋入越界与泄漏的故障程序：

```bash
cat <<'EOF' > /tmp/asan_bug.c
#include <stdio.h>
#include <stdlib.h>
#include "craft_utils/str.h"

int main() {
    /* 故障 1: 堆缓冲区越界写 (Heap Buffer Overflow) */
    constexpr size_t N = 16;
    auto buf = (char *)malloc(N);
    if (buf == nullptr) {
        return 1;
    }
    buf[N] = 'X'; /* BUG: 合法下标仅 0..15，写入第 16 号字节踩中 ASan Redzone! */
    free(buf);

    /* 故障 2: 遗漏释放导致内存泄漏 (Memory Leak) */
    craft_str_t leaked = {};
    if (craft_str_from_cstr(&leaked, "forgotten buffer") != CRAFT_OK) {
        return 1;
    }
    puts(craft_str_cstr(&leaked));
    /* BUG: 忘记调用 craft_str_free(&leaked); */
    return 0;
}
EOF
```

2. 启用 ASan 编译并运行（先捕获堆越界；若尚未完成 Milestone 2，可将下方 `labs/` 临时改为 `solutions/` 提前体验）：

```bash
gcc -std=c23 -Wall -Wextra -pedantic -g -O1 \
    -fsanitize=address -fno-omit-frame-pointer \
    -I labs/lab02_craft_utils/include \
    /tmp/asan_bug.c labs/lab02_craft_utils/src/str.c labs/lab02_craft_utils/src/err.c \
    -o /tmp/asan_bug

/tmp/asan_bug
```

**解读 ASan 报告要点**：

- `ERROR: AddressSanitizer: heap-buffer-overflow on address ...`
- `WRITE of size 1 at ...` 精确定位到 `asan_bug.c:12`！
- `Shadow bytes around the buggy address:` 中 `[fa]` 代表堆右红区（Heap left/right redzone），`00 00` 代表合法的 16 字节堆块。

3. 修复第 12 行（改为 `buf[N - 1] = 'X';`）后重新编译运行，观察 **LeakSanitizer** 立即捕获第 2 个故障：

```text
=================================================================
==...==ERROR: LeakSanitizer: detected memory leaks

Direct leak of 32 byte(s) in 1 object(s) allocated from:
    #0 ... in realloc ...
    #1 ... in craft_str_reserve labs/lab02_craft_utils/src/str.c:...
    #2 ... in craft_str_from_cstr labs/lab02_craft_utils/src/str.c:...
    #3 ... in main /tmp/asan_bug.c:...
```

4. 补上 `craft_str_free(&leaked);` 后重新运行，返回码 `0`，零错误、零泄漏！清理临时文件：

```bash
rm -f /tmp/asan_bug.c /tmp/asan_bug
```

---

## 实验 3：UBSan 捕获有符号整数溢出与 C23 安全算术修复

### 场景模拟

在 C 语言中， **无符号整数溢出定义为模 $2^N$ 回绕**，而 **有符号整数溢出属于未定义行为（Undefined Behavior）**。当启用 `-O2`
优化时，编译器会假设“有符号溢出绝不会发生”，甚至直接把你写的防御性判断 `if (a + b < 0)` 优化删除！

### 演练步骤

1. 编写触发有符号溢出的验证程序：

```bash
cat <<'EOF' > /tmp/ubsan_bug.c
#include <stdint.h>
#include <stdio.h>

static int32_t unsafe_add(int32_t a, int32_t b) {
    return a + b; /* 当 a == INT32_MAX 且 b == 1 时触发有符号溢出 UB! */
}

int main() {
    int32_t a = INT32_MAX;
    int32_t b = 1;
    int32_t res = unsafe_add(a, b);
    printf("res = %d\n", res);
    return 0;
}
EOF
```

2. 启用 UBSan 编译并运行：

```bash
gcc -std=c23 -Wall -Wextra -pedantic -g -O1 \
    -fsanitize=undefined -fno-omit-frame-pointer \
    /tmp/ubsan_bug.c -o /tmp/ubsan_bug

UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 /tmp/ubsan_bug
```

**观察报错**：

```text
/tmp/ubsan_bug.c:5:14: runtime error: signed integer overflow: 2147483647 + 1 cannot be represented in type 'int'
```

3. **Modern C23 标准安全修复（`<stdckdint.h>` 溢出检查算术）**：
   直接调用 C23 标准头文件 `<stdckdint.h>` 提供的 `ckd_add`（以及 `ckd_sub` / `ckd_mul`），溢出时返回 `true`，无溢出时写入
   `*out` 并返回 `false`：
   ```c
   #include <stdckdint.h>
   #include <stdint.h>

   [[nodiscard]] static bool safe_add_i32(int32_t a, int32_t b, int32_t *out) {
       return !ckd_add(out, a, b);
   }
   ```

清理临时文件：

```bash
rm -f /tmp/ubsan_bug.c /tmp/ubsan_bug
```

---

## 课后思考与自测

1. 为什么在 `.h` 头文件中定义文件作用域数值常量时，必须写 `static constexpr` 而不是裸 `constexpr`？如果写了裸 `constexpr`
   且该头文件被两个 `.c` 文件同时包含，链接期在 ELF 符号表层面会发生什么？
2. 在 `lab02_craft_utils/src/str.c` 的 `craft_str_append_fmt` 中，如果去掉 `va_copy`，直接将同一个 `va_list` 连续传给两次
   `vsnprintf`，为什么在 x86-64 Linux 上会崩溃或输出乱码？
3. 在 `craft_vec_t` 中，为什么 `data` 字段选择定义为 `uint8_t *` 而不是 `void *`？如果你将其改为 `void *` 并执行
   `v->data + offset`，在 `-std=c23 -pedantic` 下编译器会报告什么？
4. 为什么 ASan 仅靠 `-fsanitize=address` 就能在 `free(p)` 之后继续访问 `*p` 时捕获 Use-After-Free？Quarantine（隔离区）与
   Shadow Memory（`0xFD`）是如何协同工作的？
5. 在 `craft_cli_parse` 中，C23 标准库 `strchr(const char *s, int c)` 的返回值为什么是 `const char *`？这对保持整个代码的
   const 正确性有何工程价值？

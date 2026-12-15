#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "craft_utils/str.h"

#include <stdarg.h>
#include <stdckdint.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Milestone 2: 动态拥有型字符串 (craft_str_t)
 * 任务书：docs/stage02_build/week06_lab02_design_and_debug.md
 * 验收命令：
 *   cmake --build build --target test_craft_utils -j
 *   ctest --test-dir build -R lab02_m2_str --output-on-failure -V
 *
 * 核心不变式（务必在每个函数返回后都满足）：
 *   1. 若 s->data == nullptr，则 s->len == 0 && s->cap == 0。
 *   2. 若 s->data != nullptr，则 s->len < s->cap 且 s->data[s->len] == '\0'。
 *   3. 扩容按 2 倍几何增长（起始最小容量为 CRAFT_STR_MIN_CAP），用 <stdckdint.h> 防溢出并保证 realloc 失败安全。
 */

enum CraftErr craft_str_init(
    [[maybe_unused]] craft_str_t* s,
    [[maybe_unused]] size_t init_cap
)
{
    /*
     * TODO(Milestone 2):
     *   1. s == nullptr 返回 CRAFT_ERR_INVALID_ARG。
     *   2. 将 *s 清零（*s = (craft_str_t){};）。
     *   3. 若 init_cap == 0 直接返回 CRAFT_OK（懒分配，不调用 malloc）。
     *   4. 否则调用 craft_str_reserve(s, init_cap)。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_str_from_cstr(
    [[maybe_unused]] craft_str_t* s,
    [[maybe_unused]] const char* cstr
)
{
    /*
     * TODO(Milestone 2):
     *   1. 检查 s == nullptr || cstr == nullptr。
     *   2. 清零 *s，测出 n = strlen(cstr)，预留至少 n 字节（含尾部 '\0'）。
     *   3. 拷贝 n + 1 字节到 s->data，并设置 s->len = n。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_str_reserve(
    [[maybe_unused]] craft_str_t* s,
    [[maybe_unused]] size_t min_len
)
{
    /*
     * TODO(Milestone 2):
     *   1. 检查 s == nullptr -> CRAFT_ERR_INVALID_ARG。
     *   2. 用 ckd_add(&required, min_len, (size_t)1) 计算含 '\0' 所需容量，溢出返回 CRAFT_ERR_OVERFLOW。
     *   3. 若 required <= s->cap，无需扩容直接 CRAFT_OK。
     *   4. 计算 new_cap：初始取 (s->cap > 0) ? s->cap : CRAFT_STR_MIN_CAP，
     *      用 ckd_mul(&doubled, new_cap, (size_t)2) 安全倍增直到 >= required。
     *   5. 使用临时变量接收 realloc(s->data, new_cap)，失败返回 CRAFT_ERR_NOMEM 且保持原指针有效！
     *   6. 若原先 s->data == nullptr，将新缓冲区的 grown[0] 设为 '\0'。
     *   7. 更新 s->data 和 s->cap。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_str_append_n(
    [[maybe_unused]] craft_str_t* s,
    [[maybe_unused]] const char* bytes,
    [[maybe_unused]] size_t n
)
{
    /*
     * TODO(Milestone 2):
     *   1. 检查 s == nullptr || (bytes == nullptr && n > 0)。
     *   2. n == 0 时直接返回 CRAFT_OK。
     *   3. 用 ckd_add(&new_len, s->len, n) 防溢出，溢出返回 CRAFT_ERR_OVERFLOW。
     *   4. 调用 craft_str_reserve(s, new_len)，拷贝 n 字节，更新 s->len 并补 '\0'。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_str_append(
    [[maybe_unused]] craft_str_t* s,
    [[maybe_unused]] const char* cstr
)
{
    /*
     * TODO(Milestone 2):
     *   检查空指针后复用 craft_str_append_n(s, cstr, strlen(cstr))。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_str_append_fmt(
    [[maybe_unused]] craft_str_t* s,
    [[maybe_unused]] const char* fmt,
    ...
)
{
    /*
     * TODO(Milestone 2):
     *   使用 C23 va_start(args) + va_copy 实现两段式 vsnprintf：
     *   1. 第一次用 args_copy 调用 vsnprintf(nullptr, 0, fmt, args_copy) 测算所需长度 needed。
     *   2. 处理 needed < 0 (CRAFT_ERR_IO)、needed == 0 (CRAFT_OK) 与 ckd_add 溢出检查。
     *   3. 调用 craft_str_reserve(s, new_len)。
     *   4. 第二次用原始 args 写入 s->data + s->len（缓冲区大小为 add_len + 1），更新 s->len。
     *   注意在所有提前返回路径都正确调用 va_end！
     */
    return CRAFT_ERR_INVALID_ARG;
}

bool craft_str_slice_eq(
    [[maybe_unused]] const craft_str_t* s,
    [[maybe_unused]] size_t offset,
    [[maybe_unused]] size_t len,
    [[maybe_unused]] const char* expected
)
{
    /*
     * TODO(Milestone 2):
     *   1. 检查 s == nullptr || expected == nullptr。
     *   2. 用 ckd_add(&end, offset, len) || end > s->len 一步防溢出并检查越界。
     *   3. 校验 strlen(expected) == len；len == 0 返回 true；s->data == nullptr 返回 false。
     *   4. 用 memcmp 比较 s->data + offset 与 expected。
     */
    return false;
}

const char* craft_str_cstr([[maybe_unused]] const craft_str_t* s)
{
    /*
     * TODO(Milestone 2):
     *   若 s == nullptr || s->data == nullptr 返回 ""，否则返回 s->data。
     */
    return "";
}

void craft_str_clear([[maybe_unused]] craft_str_t* s)
{
    /*
     * TODO(Milestone 2):
     *   清空内容但保留已分配的 cap（s->len = 0；若 s->data != nullptr，置 s->data[0] = '\0'）。
     */
}

void craft_str_free([[maybe_unused]] craft_str_t* s)
{
    /*
     * TODO(Milestone 2):
     *   幂等释放：s == nullptr 直接返回；否则 free(s->data) 并将 *s 整体清零。
     */
}

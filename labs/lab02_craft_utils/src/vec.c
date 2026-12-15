#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "craft_utils/vec.h"

#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Milestone 3: 类型安全泛型动态数组 (craft_vec_t)
 * 任务书：docs/stage02_build/week06_lab02_design_and_debug.md
 * 验收命令：
 *   cmake --build build --target test_craft_utils -j
 *   ctest --test-dir build -R lab02_m3_vec --output-on-failure -V
 *
 * 关键设计要点：
 *   - 底层 data 为 uint8_t *，第 index 个元素的字节地址为 v->data + (index * v->elem_size)。
 *   - 绝不对 void * 做算术运算（-Wpedantic 严格禁止）。
 *   - *_sized 函数校验传入 elem_size == v->elem_size，与 vec.h 中的 C23 typeof 宏配合实现类型保护。
 */

enum CraftErr craft_vec_init(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] size_t elem_size,
    [[maybe_unused]] size_t init_cap
)
{
    /*
     * TODO(Milestone 3):
     *   1. v == nullptr || elem_size == 0 -> CRAFT_ERR_INVALID_ARG。
     *   2. 初始化 *v（data=nullptr, elem_size=elem_size, len=0, cap=0）。
     *   3. init_cap == 0 返回 CRAFT_OK，否则调用 craft_vec_reserve(v, init_cap)。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_vec_reserve(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] size_t min_cap
)
{
    /*
     * TODO(Milestone 3):
     *   1. v == nullptr || v->elem_size == 0 -> CRAFT_ERR_INVALID_ARG。
     *   2. min_cap <= v->cap -> CRAFT_OK。
     *   3. 以 CRAFT_VEC_MIN_CAP 为底，用 ckd_mul(&doubled, new_cap, (size_t)2) 安全倍增至 >= min_cap。
     *   4. 用 ckd_mul(&total_bytes, new_cap, v->elem_size) 防乘法溢出，溢出返回 CRAFT_ERR_OVERFLOW。
     *   5. 安全 realloc(v->data, total_bytes)，失败返回 CRAFT_ERR_NOMEM。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_vec_push(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] const void* elem
)
{
    /*
     * TODO(Milestone 3):
     *   1. 校验 v, elem, v->elem_size。
     *   2. 若 v->len == v->cap，用 ckd_add(&need_cap, v->len, (size_t)1) 防溢出，再 reserve(v, need_cap)。
     *   3. memcpy 写入 v->data + (v->len * v->elem_size)，递增 v->len。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_vec_push_sized(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] const void* elem,
    [[maybe_unused]] size_t elem_size
)
{
    /*
     * TODO(Milestone 3):
     *   校验空指针与 elem_size == v->elem_size，然后委托给 craft_vec_push。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_vec_pop(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] void* out_elem
)
{
    /*
     * TODO(Milestone 3):
     *   1. v == nullptr || v->elem_size == 0 -> CRAFT_ERR_INVALID_ARG。
     *   2. v->len == 0 -> CRAFT_ERR_OUT_OF_RANGE。
     *   3. v->len -= 1；若 out_elem != nullptr，将尾部元素 memcpy 拷出到 out_elem。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_vec_pop_sized(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] void* out_elem,
    [[maybe_unused]] size_t elem_size
)
{
    /*
     * TODO(Milestone 3):
     *   校验 v、elem_size != 0 以及 v->elem_size == elem_size，委托给 craft_vec_pop。
     */
    return CRAFT_ERR_INVALID_ARG;
}

enum CraftErr craft_vec_set_sized(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] size_t index,
    [[maybe_unused]] const void* elem,
    [[maybe_unused]] size_t elem_size
)
{
    /*
     * TODO(Milestone 3):
     *   校验参数与宽度一致；index >= v->len 返回 CRAFT_ERR_OUT_OF_RANGE；
     *   否则 memcpy 覆盖第 index 个元素。
     */
    return CRAFT_ERR_INVALID_ARG;
}

void* craft_vec_at(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] size_t index
)
{
    /*
     * TODO(Milestone 3):
     *   越界或空指针返回 nullptr，否则返回 v->data + (index * v->elem_size)。
     */
    return nullptr;
}

const void* craft_vec_at_const(
    [[maybe_unused]] const craft_vec_t* v,
    [[maybe_unused]] size_t index
)
{
    /*
     * TODO(Milestone 3):
     *   同 craft_vec_at，保持 const 正确性。
     */
    return nullptr;
}

void* craft_vec_at_sized(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] size_t index,
    [[maybe_unused]] size_t elem_size
)
{
    /*
     * TODO(Milestone 3):
     *   校验 v->elem_size == elem_size，委托给 craft_vec_at。
     */
    return nullptr;
}

const void* craft_vec_at_const_sized(
    [[maybe_unused]] const craft_vec_t* v,
    [[maybe_unused]] size_t index,
    [[maybe_unused]] size_t elem_size
)
{
    /*
     * TODO(Milestone 3):
     *   校验 v->elem_size == elem_size，委托给 craft_vec_at_const。
     */
    return nullptr;
}

void* craft_vec_data_sized(
    [[maybe_unused]] craft_vec_t* v,
    [[maybe_unused]] size_t elem_size
)
{
    /*
     * TODO(Milestone 3):
     *   当 v == nullptr || v->elem_size != elem_size || v->len == 0 时返回 nullptr，
     *   否则返回 v->data（供 CRAFT_VEC_FOREACH 宏安全迭代空容器）。
     */
    return nullptr;
}

size_t craft_vec_len([[maybe_unused]] const craft_vec_t* v)
{
    /* TODO(Milestone 3): 返回 (v != nullptr) ? v->len : 0。 */
    return 0;
}

void craft_vec_clear([[maybe_unused]] craft_vec_t* v)
{
    /* TODO(Milestone 3): 将 v->len 置 0，保留已分配的 cap。 */
}

void craft_vec_free([[maybe_unused]] craft_vec_t* v)
{
    /* TODO(Milestone 3): 幂等释放 v->data 并将 *v 整体清零。 */
}

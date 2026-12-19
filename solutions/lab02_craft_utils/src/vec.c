#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "craft_utils/vec.h"

#include <stdckdint.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum CraftErr craft_vec_init(craft_vec_t* v, size_t elem_size, size_t init_cap)
{
    if (v == nullptr || elem_size == 0)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    *v = (craft_vec_t)
    {
        .data = nullptr,
        .elem_size = elem_size,
        .len = 0,
        .cap = 0,
    };
    if (init_cap == 0)
    {
        return CRAFT_OK;
    }
    return craft_vec_reserve(v, init_cap);
}

enum CraftErr craft_vec_reserve(craft_vec_t* v, size_t min_cap)
{
    if (v == nullptr || v->elem_size == 0)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    if (min_cap <= v->cap)
    {
        return CRAFT_OK;
    }

    size_t new_cap = (v->cap > 0) ? v->cap : CRAFT_VEC_MIN_CAP;
    while (new_cap < min_cap)
    {
        size_t doubled = 0;
        if (ckd_mul(&doubled, new_cap, (size_t)2))
        {
            new_cap = min_cap;
            break;
        }
        new_cap = doubled;
    }

    size_t total_bytes = 0;
    if (ckd_mul(&total_bytes, new_cap, v->elem_size))
    {
        return CRAFT_ERR_OVERFLOW;
    }

    auto grown = (uint8_t*)realloc(v->data, total_bytes);
    if (grown == nullptr)
    {
        return CRAFT_ERR_NOMEM;
    }

    v->data = grown;
    v->cap = new_cap;
    return CRAFT_OK;
}

enum CraftErr craft_vec_push(craft_vec_t* v, const void* elem)
{
    if (v == nullptr || elem == nullptr || v->elem_size == 0)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    bool aliases = false;
    size_t src_off = 0;
    if (v->data != nullptr && v->cap > 0)
    {
        size_t cap_bytes = 0;
        if (!ckd_mul(&cap_bytes, v->cap, v->elem_size))
        {
            auto buf_start = (uintptr_t)v->data;
            auto src_addr = (uintptr_t)elem;
            if (src_addr >= buf_start && (src_addr - buf_start) < cap_bytes)
            {
                aliases = true;
                src_off = (size_t)(src_addr - buf_start);
            }
        }
    }
    if (v->len == v->cap)
    {
        size_t need_cap = 0;
        if (ckd_add(&need_cap, v->len, (size_t)1))
        {
            return CRAFT_ERR_OVERFLOW;
        }
        auto err = craft_vec_reserve(v, need_cap);
        if (err != CRAFT_OK)
        {
            return err;
        }
    }

    const void* src = aliases ? (const void*)(v->data + src_off) : elem;
    memmove(v->data + (v->len * v->elem_size), src, v->elem_size);
    v->len += 1;
    return CRAFT_OK;
}

enum CraftErr craft_vec_push_sized(
    craft_vec_t* v,
    const void* elem,
    size_t elem_size
)
{
    if (v == nullptr || elem == nullptr || elem_size == 0)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    if (v->elem_size != elem_size)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    return craft_vec_push(v, elem);
}

enum CraftErr craft_vec_pop(craft_vec_t* v, void* out_elem)
{
    if (v == nullptr || v->elem_size == 0)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    if (v->len == 0)
    {
        return CRAFT_ERR_OUT_OF_RANGE;
    }

    v->len -= 1;
    if (out_elem != nullptr)
    {
        memcpy(out_elem, v->data + (v->len * v->elem_size), v->elem_size);
    }
    return CRAFT_OK;
}

enum CraftErr craft_vec_pop_sized(
    craft_vec_t* v,
    void* out_elem,
    size_t elem_size
)
{
    if (v == nullptr || elem_size == 0)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    if (v->elem_size != elem_size)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    return craft_vec_pop(v, out_elem);
}

enum CraftErr craft_vec_set_sized(
    craft_vec_t* v,
    size_t index,
    const void* elem,
    size_t elem_size
)
{
    if (v == nullptr || elem == nullptr || elem_size == 0 || v->elem_size != elem_size)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    if (index >= v->len)
    {
        return CRAFT_ERR_OUT_OF_RANGE;
    }
    memmove(v->data + (index * v->elem_size), elem, v->elem_size);
    return CRAFT_OK;
}

void* craft_vec_at(craft_vec_t* v, size_t index)
{
    if (v == nullptr || v->data == nullptr || index >= v->len)
    {
        return nullptr;
    }
    return v->data + (index * v->elem_size);
}

const void* craft_vec_at_const(const craft_vec_t* v, size_t index)
{
    if (v == nullptr || v->data == nullptr || index >= v->len)
    {
        return nullptr;
    }
    return v->data + (index * v->elem_size);
}

void* craft_vec_at_sized(craft_vec_t* v, size_t index, size_t elem_size)
{
    if (v == nullptr || v->elem_size != elem_size)
    {
        return nullptr;
    }
    return craft_vec_at(v, index);
}

const void* craft_vec_at_const_sized(
    const craft_vec_t* v,
    size_t index,
    size_t elem_size
)
{
    if (v == nullptr || v->elem_size != elem_size)
    {
        return nullptr;
    }
    return craft_vec_at_const(v, index);
}

void* craft_vec_data_sized(craft_vec_t* v, size_t elem_size)
{
    if (v == nullptr || v->elem_size != elem_size || v->len == 0)
    {
        return nullptr;
    }
    return v->data;
}

size_t craft_vec_len(const craft_vec_t* v)
{
    return (v != nullptr) ? v->len : 0;
}

void craft_vec_clear(craft_vec_t* v)
{
    if (v == nullptr)
    {
        return;
    }
    v->len = 0;
}

void craft_vec_free(craft_vec_t* v)
{
    if (v == nullptr)
    {
        return;
    }
    free(v->data);
    *v = (craft_vec_t)
    {
    };
}
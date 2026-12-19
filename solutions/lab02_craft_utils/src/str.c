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

enum CraftErr craft_str_init(craft_str_t* s, size_t init_cap)
{
    if (s == nullptr)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    *s = (craft_str_t)
    {
    };
    if (init_cap == 0)
    {
        return CRAFT_OK;
    }
    return craft_str_reserve(s, init_cap);
}

enum CraftErr craft_str_from_cstr(craft_str_t* s, const char* cstr)
{
    if (s == nullptr || cstr == nullptr)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    *s = (craft_str_t)
    {
    };
    auto n = strlen(cstr);
    auto err = craft_str_reserve(s, n);
    if (err != CRAFT_OK)
    {
        return err;
    }
    memcpy(s->data, cstr, n + 1);
    s->len = n;
    return CRAFT_OK;
}

enum CraftErr craft_str_reserve(craft_str_t* s, size_t min_len)
{
    if (s == nullptr)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    size_t required = 0;
    if (ckd_add(&required, min_len, (size_t)1))
    {
        return CRAFT_ERR_OVERFLOW;
    }
    if (required <= s->cap)
    {
        return CRAFT_OK;
    }

    size_t new_cap = (s->cap > 0) ? s->cap : CRAFT_STR_MIN_CAP;
    while (new_cap < required)
    {
        size_t doubled = 0;
        if (ckd_mul(&doubled, new_cap, (size_t)2))
        {
            new_cap = required;
            break;
        }
        new_cap = doubled;
    }

    auto grown = (char*)realloc(s->data, new_cap);
    if (grown == nullptr)
    {
        return CRAFT_ERR_NOMEM;
    }
    if (s->data == nullptr)
    {
        grown[0] = '\0';
    }
    s->data = grown;
    s->cap = new_cap;
    return CRAFT_OK;
}

enum CraftErr craft_str_append_n(craft_str_t* s, const char* bytes, size_t n)
{
    if (s == nullptr || (bytes == nullptr && n > 0))
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    if (n == 0)
    {
        return CRAFT_OK;
    }
    size_t new_len = 0;
    if (ckd_add(&new_len, s->len, n))
    {
        return CRAFT_ERR_OVERFLOW;
    }

    bool aliases = false;
    size_t src_off = 0;
    if (s->data != nullptr && s->cap > 0)
    {
        auto buf_start = (uintptr_t)s->data;
        auto src_addr = (uintptr_t)bytes;
        if (src_addr >= buf_start && (src_addr - buf_start) < s->cap)
        {
            aliases = true;
            src_off = (size_t)(src_addr - buf_start);
        }
    }

    auto err = craft_str_reserve(s, new_len);
    if (err != CRAFT_OK)
    {
        return err;
    }

    const char* src = aliases ? (s->data + src_off) : bytes;
    memmove(s->data + s->len, src, n);
    s->len = new_len;
    s->data[s->len] = '\0';
    return CRAFT_OK;
}

enum CraftErr craft_str_append(craft_str_t* s, const char* cstr)
{
    if (s == nullptr || cstr == nullptr)
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    return craft_str_append_n(s, cstr, strlen(cstr));
}

enum CraftErr craft_str_append_fmt(craft_str_t* s, const char* fmt, ...)
{
    if (s == nullptr || fmt == nullptr)
    {
        return CRAFT_ERR_INVALID_ARG;
    }

    va_list args;
    va_start(args);

    va_list args_copy;
    va_copy(args_copy, args);
    int needed = vsnprintf(nullptr, 0, fmt, args_copy);
    va_end(args_copy);

    if (needed < 0)
    {
        va_end(args);
        return CRAFT_ERR_IO;
    }

    auto add_len = (size_t)needed;
    if (add_len == 0)
    {
        va_end(args);
        return CRAFT_OK;
    }
    size_t new_len = 0;
    if (ckd_add(&new_len, s->len, add_len))
    {
        va_end(args);
        return CRAFT_ERR_OVERFLOW;
    }

    /* Format into a temporary buffer so fmt and %s arguments may safely alias s->data. */
    constexpr size_t STACK_BUF_SIZE = 256;
    char stack_buf[STACK_BUF_SIZE] = {};
    char* tmp = stack_buf;
    bool heap_tmp = false;
    if (add_len >= STACK_BUF_SIZE)
    {
        size_t tmp_cap = 0;
        if (ckd_add(&tmp_cap, add_len, (size_t)1))
        {
            va_end(args);
            return CRAFT_ERR_OVERFLOW;
        }
        tmp = (char*)malloc(tmp_cap);
        if (tmp == nullptr)
        {
            va_end(args);
            return CRAFT_ERR_NOMEM;
        }
        heap_tmp = true;
    }

    int written = vsnprintf(tmp, add_len + 1, fmt, args);
    va_end(args);

    if (written < 0 || (size_t)written != add_len)
    {
        if (heap_tmp)
        {
            free(tmp);
        }
        return CRAFT_ERR_IO;
    }

    auto err = craft_str_append_n(s, tmp, add_len);
    if (heap_tmp)
    {
        free(tmp);
    }
    return err;
}

bool craft_str_slice_eq(
    const craft_str_t* s,
    size_t offset,
    size_t len,
    const char* expected
)
{
    if (s == nullptr || expected == nullptr)
    {
        return false;
    }
    size_t end = 0;
    if (ckd_add(&end, offset, len) || end > s->len)
    {
        return false;
    }
    auto exp_len = strlen(expected);
    if (exp_len != len)
    {
        return false;
    }
    if (len == 0)
    {
        return true;
    }
    if (s->data == nullptr)
    {
        return false;
    }
    return memcmp(s->data + offset, expected, len) == 0;
}

const char* craft_str_cstr(const craft_str_t* s)
{
    if (s == nullptr || s->data == nullptr)
    {
        return "";
    }
    return s->data;
}

void craft_str_clear(craft_str_t* s)
{
    if (s == nullptr)
    {
        return;
    }
    s->len = 0;
    if (s->data != nullptr)
    {
        s->data[0] = '\0';
    }
}

void craft_str_free(craft_str_t* s)
{
    if (s == nullptr)
    {
        return;
    }
    free(s->data);
    *s = (craft_str_t)
    {
    };
}
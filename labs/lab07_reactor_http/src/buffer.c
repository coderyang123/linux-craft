#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "buffer.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void buf_compact_inplace(craft_buf_t* buf)
{
    if (buf->read_pos == 0)
    {
        return;
    }
    auto readable = buf->write_pos - buf->read_pos;
    if (readable > 0)
    {
        memmove(buf->data, buf->data + buf->read_pos, readable);
    }
    buf->read_pos = 0;
    buf->write_pos = readable;
}

[[nodiscard]] static bool buf_ensure_writable(craft_buf_t* buf, size_t needed)
{
    if (buf == nullptr || buf->data == nullptr)
    {
        return false;
    }
    if (buf->capacity - buf->write_pos >= needed)
    {
        return true;
    }

    auto readable = buf->write_pos - buf->read_pos;
    if (needed > CRAFT_BUF_MAX_CAP || readable > CRAFT_BUF_MAX_CAP - needed)
    {
        return false;
    }

    // Compact first: reuse already-consumed head space without reallocating.
    if (buf->read_pos > 0)
    {
        buf_compact_inplace(buf);
        if (buf->capacity - buf->write_pos >= needed)
        {
            return true;
        }
    }

    auto required = readable + needed;
    auto new_cap = (buf->capacity > 0) ? buf->capacity : CRAFT_BUF_DEFAULT_CAP;
    while (new_cap < required)
    {
        if (new_cap >= CRAFT_BUF_MAX_CAP / 2)
        {
            new_cap = CRAFT_BUF_MAX_CAP;
            break;
        }
        new_cap *= 2;
    }
    if (new_cap < required)
    {
        return false;
    }

    auto grown = (uint8_t*)realloc(buf->data, new_cap);
    if (grown == nullptr)
    {
        return false;
    }
    buf->data = grown;
    buf->capacity = new_cap;
    return true;
}

bool buf_init(craft_buf_t* buf, size_t initial_cap)
{
    if (buf == nullptr)
    {
        return false;
    }
    *buf = (craft_buf_t)
    {
    };

    auto cap = (initial_cap == 0) ? CRAFT_BUF_DEFAULT_CAP : initial_cap;
    if (cap > CRAFT_BUF_MAX_CAP)
    {
        return false;
    }

    auto mem = (uint8_t*)malloc(cap);
    if (mem == nullptr)
    {
        return false;
    }
    buf->data = mem;
    buf->read_pos = 0;
    buf->write_pos = 0;
    buf->capacity = cap;
    return true;
}

void buf_free(craft_buf_t* buf)
{
    if (buf == nullptr)
    {
        return;
    }
    free(buf->data);
    *buf = (craft_buf_t)
    {
    };
}

bool buf_append(craft_buf_t* buf, const void* src, size_t len)
{
    if (buf == nullptr)
    {
        return false;
    }
    if (len == 0)
    {
        return true;
    }
    if (src == nullptr)
    {
        return false;
    }
    if (!buf_ensure_writable(buf, len))
    {
        return false;
    }
    memcpy(buf->data + buf->write_pos, src, len);
    buf->write_pos += len;
    return true;
}

bool buf_append_str(craft_buf_t* buf, const char* str)
{
    if (str == nullptr)
    {
        return false;
    }
    return buf_append(buf, str, strlen(str));
}

bool buf_append_fmt(craft_buf_t* buf, const char* fmt, ...)
{
    if (buf == nullptr || fmt == nullptr)
    {
        return false;
    }

    va_list ap;
    va_start(ap, fmt);
    va_list ap_copy;
    va_copy(ap_copy, ap);

    auto needed = vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);

    if (needed < 0)
    {
        va_end(ap_copy);
        return false;
    }

    auto need_sz = (size_t)needed;
    if (need_sz == 0)
    {
        va_end(ap_copy);
        return true;
    }
    if (!buf_ensure_writable(buf, need_sz + 1))
    {
        va_end(ap_copy);
        return false;
    }

    auto written = vsnprintf((char*)(buf->data + buf->write_pos), need_sz + 1, fmt, ap_copy);
    va_end(ap_copy);

    if (written < 0 || (size_t)written != need_sz)
    {
        return false;
    }
    buf->write_pos += need_sz;
    return true;
}

size_t buf_readable(const craft_buf_t* buf)
{
    if (buf == nullptr || buf->write_pos < buf->read_pos)
    {
        return 0;
    }
    return buf->write_pos - buf->read_pos;
}

size_t buf_writable(const craft_buf_t* buf)
{
    if (buf == nullptr || buf->capacity < buf->write_pos)
    {
        return 0;
    }
    return buf->capacity - buf->write_pos;
}

const uint8_t* buf_peek(const craft_buf_t* buf)
{
    if (buf == nullptr || buf->data == nullptr)
    {
        return nullptr;
    }
    return buf->data + buf->read_pos;
}

void buf_consume(craft_buf_t* buf, size_t n)
{
    if (buf == nullptr || buf->data == nullptr)
    {
        return;
    }
    auto avail = buf_readable(buf);
    if (n >= avail)
    {
        buf->read_pos = 0;
        buf->write_pos = 0;
        return;
    }
    buf->read_pos += n;
    if (buf->read_pos >= buf->capacity / 2)
    {
        buf_compact_inplace(buf);
    }
}

void buf_clear(craft_buf_t* buf)
{
    if (buf == nullptr)
    {
        return;
    }
    buf->read_pos = 0;
    buf->write_pos = 0;
}

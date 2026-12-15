#ifndef CRAFT_REACTOR_BUFFER_H
#define CRAFT_REACTOR_BUFFER_H

#include <stddef.h>
#include <stdint.h>

static constexpr size_t CRAFT_BUF_DEFAULT_CAP = 4'096;
static constexpr size_t CRAFT_BUF_MAX_CAP = 16'777'216;

static_assert(CRAFT_BUF_DEFAULT_CAP >= 64);
static_assert(CRAFT_BUF_MAX_CAP >= CRAFT_BUF_DEFAULT_CAP);

typedef struct craft_buf
{
    uint8_t* data;
    size_t read_pos;
    size_t write_pos;
    size_t capacity;
} craft_buf_t;

[[nodiscard]] bool buf_init(craft_buf_t* buf, size_t initial_cap);
void buf_free(craft_buf_t* buf);

[[nodiscard]] bool buf_append(craft_buf_t* buf, const void* src, size_t len);
[[nodiscard]] bool buf_append_str(craft_buf_t* buf, const char* str);
[[nodiscard]] bool buf_append_fmt(craft_buf_t* buf, const char* fmt, ...);

[[nodiscard]] size_t buf_readable(const craft_buf_t* buf);
[[nodiscard]] size_t buf_writable(const craft_buf_t* buf);
[[nodiscard]] const uint8_t* buf_peek(const craft_buf_t* buf);

void buf_consume(craft_buf_t* buf, size_t n);
void buf_clear(craft_buf_t* buf);

#endif // CRAFT_REACTOR_BUFFER_H

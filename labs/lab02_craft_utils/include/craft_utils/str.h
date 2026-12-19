#ifndef CRAFT_UTILS_STR_H
#define CRAFT_UTILS_STR_H

#include <stddef.h>

#include "craft_utils/err.h"

static constexpr size_t CRAFT_STR_MIN_CAP = 32;

typedef struct
{
    char* data;
    size_t len;
    size_t cap;
} craft_str_t;

/* Initialize an uninitialized craft_str_t (call craft_str_free first if already owning storage). */
[[nodiscard]] enum CraftErr craft_str_init(craft_str_t* s, size_t init_cap);

/* Initialize an uninitialized craft_str_t from a NUL-terminated C string. */
[[nodiscard]] enum CraftErr craft_str_from_cstr(craft_str_t* s, const char* cstr);

[[nodiscard]] enum CraftErr craft_str_reserve(craft_str_t* s, size_t min_len);

[[nodiscard]] enum CraftErr craft_str_append_n(craft_str_t* s, const char* bytes, size_t n);

[[nodiscard]] enum CraftErr craft_str_append(craft_str_t* s, const char* cstr);

[[nodiscard]] enum CraftErr craft_str_append_fmt(craft_str_t* s, const char* fmt, ...);

[[nodiscard]] bool craft_str_slice_eq(
    const craft_str_t* s,
    size_t offset,
    size_t len,
    const char* expected
);

[[nodiscard]] const char* craft_str_cstr(const craft_str_t* s);

void craft_str_clear(craft_str_t* s);

void craft_str_free(craft_str_t* s);

#endif /* CRAFT_UTILS_STR_H */
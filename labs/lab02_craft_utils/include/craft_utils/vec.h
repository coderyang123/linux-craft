#ifndef CRAFT_UTILS_VEC_H
#define CRAFT_UTILS_VEC_H

#include <stddef.h>
#include <stdint.h>

#include "craft_utils/err.h"

static constexpr size_t CRAFT_VEC_MIN_CAP = 8;

typedef struct
{
    uint8_t* data;
    size_t elem_size;
    size_t len;
    size_t cap;
} craft_vec_t;

[[nodiscard]] enum CraftErr craft_vec_init(craft_vec_t* v, size_t elem_size, size_t init_cap);

[[nodiscard]] enum CraftErr craft_vec_reserve(craft_vec_t* v, size_t min_cap);

[[nodiscard]] enum CraftErr craft_vec_push(craft_vec_t* v, const void* elem);

[[nodiscard]] enum CraftErr craft_vec_push_sized(
    craft_vec_t* v,
    const void* elem,
    size_t elem_size
);

[[nodiscard]] enum CraftErr craft_vec_pop(craft_vec_t* v, void* out_elem);

[[nodiscard]] enum CraftErr craft_vec_pop_sized(
    craft_vec_t* v,
    void* out_elem,
    size_t elem_size
);

[[nodiscard]] enum CraftErr craft_vec_set_sized(
    craft_vec_t* v,
    size_t index,
    const void* elem,
    size_t elem_size
);

[[nodiscard]] void* craft_vec_at(craft_vec_t* v, size_t index);

[[nodiscard]] const void* craft_vec_at_const(const craft_vec_t* v, size_t index);

[[nodiscard]] void* craft_vec_at_sized(craft_vec_t* v, size_t index, size_t elem_size);

[[nodiscard]] const void* craft_vec_at_const_sized(
    const craft_vec_t* v,
    size_t index,
    size_t elem_size
);

[[nodiscard]] void* craft_vec_data_sized(craft_vec_t* v, size_t elem_size);

[[nodiscard]] size_t craft_vec_len(const craft_vec_t* v);

void craft_vec_clear(craft_vec_t* v);

void craft_vec_free(craft_vec_t* v);

/*
 * Pure ISO C23 typeof/typeof_unqual type-safe convenience macros.
 *
 * Caveats:
 *   - Backing storage comes from realloc(), so elements must satisfy
 *     alignof(T) <= alignof(max_align_t).
 *   - Runtime type checking validates sizeof(T) only (distinct types with the
 *     same byte size, such as int and float, are not distinguished).
 */

#define CRAFT_VEC_INIT(vec_ptr, T, init_cap) \
    craft_vec_init((vec_ptr), sizeof(T), (init_cap))

#define CRAFT_VEC_PUSH(vec_ptr, val) \
    craft_vec_push_sized((vec_ptr), (typeof_unqual(val)[1]){ (val) }, sizeof(val))

#define CRAFT_VEC_SET(vec_ptr, idx, val) \
    craft_vec_set_sized((vec_ptr), (idx), (typeof_unqual(val)[1]){ (val) }, sizeof(val))

/* vec_ptr should be a side-effect-free pointer expression; out_ptr may be nullptr. */
#define CRAFT_VEC_POP(vec_ptr, out_ptr)                                           \
    craft_vec_pop_sized(                                                          \
        (vec_ptr),                                                                \
        (out_ptr),                                                                \
        _Generic((out_ptr),                                                       \
            typeof(nullptr): ((vec_ptr) != nullptr ? (vec_ptr)->elem_size : 0),   \
            void*: ((vec_ptr) != nullptr ? (vec_ptr)->elem_size : 0),             \
            default: sizeof(*_Generic((out_ptr),                                  \
                typeof(nullptr): (const uint8_t*)nullptr,                         \
                void*: (const uint8_t*)nullptr,                                   \
                default: (out_ptr)))))

#define CRAFT_VEC_AT(vec_ptr, T, idx) \
    ((typeof(T) *)craft_vec_at_sized((vec_ptr), (idx), sizeof(T)))

#define CRAFT_VEC_AT_CONST(vec_ptr, T, idx) \
    ((const typeof(T) *)craft_vec_at_const_sized((vec_ptr), (idx), sizeof(T)))

/* vec_ptr should be a side-effect-free pointer expression */
#define CRAFT_VEC_FOREACH(T, elem_ptr, vec_ptr)                                        \
    for (typeof(T) *elem_ptr = (typeof(T) *)craft_vec_data_sized((vec_ptr), sizeof(T)),\
                   *craft_end_##elem_ptr = (elem_ptr != nullptr)                       \
                       ? (elem_ptr + craft_vec_len(vec_ptr))                           \
                       : nullptr;                                                      \
         elem_ptr != craft_end_##elem_ptr;                                             \
         ++elem_ptr)

#endif /* CRAFT_UTILS_VEC_H */
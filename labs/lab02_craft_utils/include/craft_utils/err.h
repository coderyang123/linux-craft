#ifndef CRAFT_UTILS_ERR_H
#define CRAFT_UTILS_ERR_H

#include <stdint.h>

enum CraftErr : uint8_t
{
    CRAFT_OK = 0,
    CRAFT_ERR_INVALID_ARG = 1,
    CRAFT_ERR_NOMEM = 2,
    CRAFT_ERR_OVERFLOW = 3,
    CRAFT_ERR_OUT_OF_RANGE = 4,
    CRAFT_ERR_NOT_FOUND = 5,
    CRAFT_ERR_SYNTAX = 6,
    CRAFT_ERR_IO = 7,
};

static_assert(sizeof(enum CraftErr) == 1);

[[nodiscard]] const char* craft_err_str(enum CraftErr err);

#endif /* CRAFT_UTILS_ERR_H */

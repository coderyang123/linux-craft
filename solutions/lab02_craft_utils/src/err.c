#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "craft_utils/err.h"

const char* craft_err_str(enum CraftErr err)
{
    switch (err)
    {
    case CRAFT_OK:
        return "ok";
    case CRAFT_ERR_INVALID_ARG:
        return "invalid argument";
    case CRAFT_ERR_NOMEM:
        return "out of memory";
    case CRAFT_ERR_OVERFLOW:
        return "integer or capacity overflow";
    case CRAFT_ERR_OUT_OF_RANGE:
        return "index out of range";
    case CRAFT_ERR_NOT_FOUND:
        return "item not found";
    case CRAFT_ERR_SYNTAX:
        return "syntax error";
    case CRAFT_ERR_IO:
        return "i/o error";
    default:
        return "unknown error";
    }
}

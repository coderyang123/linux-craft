#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "craft_utils/err.h"

/*
 * Milestone 1: 统一错误码描述
 * 任务书：docs/stage02_build/week06_lab02_design_and_debug.md
 * 验收命令：
 *   cmake --build build --target test_craft_utils -j
 *   ctest --test-dir build -R lab02_m1_err --output-on-failure -V
 *
 * TODO(Milestone 1):
 *   实现 craft_err_str(enum CraftErr err)，按下列映射返回只读静态字符串：
 *     CRAFT_OK               -> "ok"
 *     CRAFT_ERR_INVALID_ARG  -> "invalid argument"
 *     CRAFT_ERR_NOMEM        -> "out of memory"
 *     CRAFT_ERR_OVERFLOW     -> "integer or capacity overflow"
 *     CRAFT_ERR_OUT_OF_RANGE -> "index out of range"
 *     CRAFT_ERR_NOT_FOUND    -> "item not found"
 *     CRAFT_ERR_SYNTAX       -> "syntax error"
 *     CRAFT_ERR_IO           -> "i/o error"
 *     其他非法枚举值 (default) -> "unknown error"
 */
const char* craft_err_str([[maybe_unused]] enum CraftErr err)
{
    return "";
}

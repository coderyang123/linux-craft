#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "craft_utils/cli.h"

#include <string.h>

/*
 * Milestone 5: 零堆分配 CLI 参数解析器 (craft_cli)
 * 任务书：docs/stage02_build/week06_lab02_design_and_debug.md
 * 验收命令：
 *   cmake --build build --target test_craft_utils -j
 *   ctest --test-dir build -R lab02_m5_cli --output-on-failure -V
 *
 * 规则速览：
 *   - 解析前先将所有 opts[i].present = false, opts[i].value = nullptr，并将 *result 清零。
 *   - 遇到 "--" 后，后续所有参数无条件作为位置参数存入 result->positionals。
 *   - 长选项：--flag, --key=value, --key value
 *   - 短选项：-f, -k value, -k=value, -kvalue
 *   - 未知选项 -> result->error_arg = arg，返回 CRAFT_ERR_NOT_FOUND。
 *   - 缺少选项值或给 FLAG 赋了值 -> result->error_arg = arg，返回 CRAFT_ERR_SYNTAX。
 *   - 位置参数超过 CRAFT_CLI_MAX_POSITIONALS -> result->error_arg = arg，返回 CRAFT_ERR_OVERFLOW。
 */

enum CraftErr craft_cli_parse(
    [[maybe_unused]] int argc,
    [[maybe_unused]] char* const argv[],
    [[maybe_unused]] craft_cli_opt_t* opts,
    [[maybe_unused]] size_t opt_count,
    [[maybe_unused]] craft_cli_result_t* result
)
{
    /* TODO(Milestone 5): 实现完整的命令行选项与位置参数状态机 */
    return CRAFT_ERR_INVALID_ARG;
}

const craft_cli_opt_t* craft_cli_find(
    [[maybe_unused]] const craft_cli_opt_t* opts,
    [[maybe_unused]] size_t opt_count,
    [[maybe_unused]] const char* long_name
)
{
    /* TODO(Milestone 5): 按 long_name 查找对应选项定义，找不到返回 nullptr */
    return nullptr;
}

bool craft_cli_has_flag(
    [[maybe_unused]] const craft_cli_opt_t* opts,
    [[maybe_unused]] size_t opt_count,
    [[maybe_unused]] const char* long_name
)
{
    /* TODO(Milestone 5): 复用 craft_cli_find 判断该选项是否存在且 present == true */
    return false;
}

const char* craft_cli_get_value(
    [[maybe_unused]] const craft_cli_opt_t* opts,
    [[maybe_unused]] size_t opt_count,
    [[maybe_unused]] const char* long_name,
    const char* default_val
)
{
    /* TODO(Milestone 5): 若找到且 present && value != nullptr 返回 value，否则返回 default_val */
    return default_val;
}

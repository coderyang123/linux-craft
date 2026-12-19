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
 * 规则与边界契约：
 *   - 参数校验：argc < 0、(argc > 0 && argv == nullptr)、argv[i] == nullptr (1 <= i < argc)
 *     或 (opts == nullptr && opt_count > 0) 均返回 CRAFT_ERR_INVALID_ARG。
 *     允许 argc == 0、opts == nullptr && opt_count == 0、result == nullptr。
 *   - 原子提交：全部参数校验通过后才清空并写入 opts[i] 与 *result；出错时若 result != nullptr，
 *     仅更新 result->error_arg（尽量不留下半成品状态）。
 *   - 遇到 "--" 后，后续所有参数无条件作为位置参数存入 result->positionals。
 *   - 单独的 "-" 视为位置参数。
 *   - 长选项：--flag, --key=value, --key value；"--=val" 视为未知选项（CRAFT_ERR_NOT_FOUND）。
 *   - 短选项：-f, -k value, -k=value, -kvalue；FLAG 不支持打包或附带值（如 -vf、-v=1 -> CRAFT_ERR_SYNTAX）。
 *   - 重复选项采用后写覆盖语义（last-write-wins）。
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
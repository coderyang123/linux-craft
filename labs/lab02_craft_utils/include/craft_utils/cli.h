#ifndef CRAFT_UTILS_CLI_H
#define CRAFT_UTILS_CLI_H

#include <stddef.h>
#include <stdint.h>

#include "craft_utils/err.h"

enum CraftCliKind : uint8_t
{
    CRAFT_CLI_FLAG = 0,
    CRAFT_CLI_VALUE = 1,
};

static_assert(sizeof(enum CraftCliKind) == 1);

static constexpr size_t CRAFT_CLI_MAX_POSITIONALS = 32;

typedef struct
{
    char short_name;
    const char* long_name;
    enum CraftCliKind kind;
    bool present;
    const char* value;
} craft_cli_opt_t;

typedef struct
{
    const char* positionals[CRAFT_CLI_MAX_POSITIONALS];
    size_t positional_count;
    const char* error_arg;
} craft_cli_result_t;

[[nodiscard]] enum CraftErr craft_cli_parse(
    int argc,
    char* const argv[],
    craft_cli_opt_t* opts,
    size_t opt_count,
    craft_cli_result_t* result
);

[[nodiscard]] const craft_cli_opt_t* craft_cli_find(
    const craft_cli_opt_t* opts,
    size_t opt_count,
    const char* long_name
);

[[nodiscard]] bool craft_cli_has_flag(
    const craft_cli_opt_t* opts,
    size_t opt_count,
    const char* long_name
);

[[nodiscard]] const char* craft_cli_get_value(
    const craft_cli_opt_t* opts,
    size_t opt_count,
    const char* long_name,
    const char* default_val
);

#endif /* CRAFT_UTILS_CLI_H */

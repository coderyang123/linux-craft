#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "craft_utils/cli.h"

#include <string.h>

static craft_cli_opt_t* find_long_opt(
    craft_cli_opt_t* opts,
    size_t opt_count,
    const char* name,
    size_t name_len
)
{
    if (name_len == 0)
    {
        return nullptr;
    }
    for (size_t i = 0; i < opt_count; ++i)
    {
        if (opts[i].long_name == nullptr)
        {
            continue;
        }
        auto candidate_len = strlen(opts[i].long_name);
        if (candidate_len == name_len && memcmp(opts[i].long_name, name, name_len) == 0)
        {
            return &opts[i];
        }
    }
    return nullptr;
}

static craft_cli_opt_t* find_short_opt(
    craft_cli_opt_t* opts,
    size_t opt_count,
    char short_name
)
{
    if (short_name == '\0')
    {
        return nullptr;
    }
    for (size_t i = 0; i < opt_count; ++i)
    {
        if (opts[i].short_name == short_name)
        {
            return &opts[i];
        }
    }
    return nullptr;
}

static enum CraftErr push_positional(craft_cli_result_t* result, const char* arg)
{
    if (result == nullptr)
    {
        return CRAFT_OK;
    }
    if (result->positional_count >= CRAFT_CLI_MAX_POSITIONALS)
    {
        result->error_arg = arg;
        return CRAFT_ERR_OVERFLOW;
    }
    result->positionals[result->positional_count] = arg;
    result->positional_count += 1;
    return CRAFT_OK;
}

enum CraftErr craft_cli_parse(
    int argc,
    char* const argv[],
    craft_cli_opt_t* opts,
    size_t opt_count,
    craft_cli_result_t* result
)
{
    if (argc < 0 || (argc > 0 && argv == nullptr))
    {
        return CRAFT_ERR_INVALID_ARG;
    }
    if (opts == nullptr && opt_count > 0)
    {
        return CRAFT_ERR_INVALID_ARG;
    }

    for (size_t i = 0; i < opt_count; ++i)
    {
        opts[i].present = false;
        opts[i].value = nullptr;
    }
    if (result != nullptr)
    {
        *result = (craft_cli_result_t)
        {
        };
    }

    bool end_of_opts = false;

    for (int i = 1; i < argc; ++i)
    {
        const char* arg = argv[i];
        if (arg == nullptr)
        {
            return CRAFT_ERR_INVALID_ARG;
        }

        if (end_of_opts)
        {
            auto err = push_positional(result, arg);
            if (err != CRAFT_OK)
            {
                return err;
            }
            continue;
        }

        if (strcmp(arg, "--") == 0)
        {
            end_of_opts = true;
            continue;
        }

        /* Long option: --flag, --key=value, --key value */
        if (arg[0] == '-' && arg[1] == '-' && arg[2] != '\0')
        {
            const char* body = arg + 2;
            const char* eq = strchr(body, '=');
            auto name_len = (eq != nullptr) ? (size_t)(eq - body) : strlen(body);

            auto opt = find_long_opt(opts, opt_count, body, name_len);
            if (opt == nullptr)
            {
                if (result != nullptr)
                {
                    result->error_arg = arg;
                }
                return CRAFT_ERR_NOT_FOUND;
            }

            if (opt->kind == CRAFT_CLI_FLAG)
            {
                if (eq != nullptr)
                {
                    if (result != nullptr)
                    {
                        result->error_arg = arg;
                    }
                    return CRAFT_ERR_SYNTAX;
                }
                opt->present = true;
            }
            else
            {
                if (eq != nullptr)
                {
                    opt->present = true;
                    opt->value = eq + 1;
                }
                else
                {
                    if (i + 1 >= argc)
                    {
                        if (result != nullptr)
                        {
                            result->error_arg = arg;
                        }
                        return CRAFT_ERR_SYNTAX;
                    }
                    opt->present = true;
                    opt->value = argv[++i];
                }
            }
            continue;
        }

        /* Short option: -f, -k value, -k=value, -kvalue */
        if (arg[0] == '-' && arg[1] != '\0' && arg[1] != '-')
        {
            auto opt = find_short_opt(opts, opt_count, arg[1]);
            if (opt == nullptr)
            {
                if (result != nullptr)
                {
                    result->error_arg = arg;
                }
                return CRAFT_ERR_NOT_FOUND;
            }

            if (opt->kind == CRAFT_CLI_FLAG)
            {
                if (arg[2] != '\0')
                {
                    if (result != nullptr)
                    {
                        result->error_arg = arg;
                    }
                    return CRAFT_ERR_SYNTAX;
                }
                opt->present = true;
            }
            else
            {
                if (arg[2] == '=')
                {
                    opt->present = true;
                    opt->value = arg + 3;
                }
                else if (arg[2] != '\0')
                {
                    opt->present = true;
                    opt->value = arg + 2;
                }
                else
                {
                    if (i + 1 >= argc)
                    {
                        if (result != nullptr)
                        {
                            result->error_arg = arg;
                        }
                        return CRAFT_ERR_SYNTAX;
                    }
                    opt->present = true;
                    opt->value = argv[++i];
                }
            }
            continue;
        }

        /* Positional argument */
        auto err = push_positional(result, arg);
        if (err != CRAFT_OK)
        {
            return err;
        }
    }

    return CRAFT_OK;
}

const craft_cli_opt_t* craft_cli_find(
    const craft_cli_opt_t* opts,
    size_t opt_count,
    const char* long_name
)
{
    if (opts == nullptr || long_name == nullptr)
    {
        return nullptr;
    }
    for (size_t i = 0; i < opt_count; ++i)
    {
        if (opts[i].long_name != nullptr && strcmp(opts[i].long_name, long_name) == 0)
        {
            return &opts[i];
        }
    }
    return nullptr;
}

bool craft_cli_has_flag(
    const craft_cli_opt_t* opts,
    size_t opt_count,
    const char* long_name
)
{
    auto opt = craft_cli_find(opts, opt_count, long_name);
    return (opt != nullptr) && opt->present;
}

const char* craft_cli_get_value(
    const craft_cli_opt_t* opts,
    size_t opt_count,
    const char* long_name,
    const char* default_val
)
{
    auto opt = craft_cli_find(opts, opt_count, long_name);
    if (opt == nullptr || !opt->present || opt->value == nullptr)
    {
        return default_val;
    }
    return opt->value;
}

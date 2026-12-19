#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "exec.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

[[nodiscard]] static bool is_valid_env_name(const char* name, size_t len)
{
    if (name == nullptr || len == 0)
    {
        return false;
    }
    auto first = (unsigned char)name[0];
    if (!isalpha(first) && first != '_')
    {
        return false;
    }
    for (size_t i = 1; i < len; ++i)
    {
        auto ch = (unsigned char)name[i];
        if (!isalnum(ch) && ch != '_')
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] static bool parse_strict_long(const char* s,
                                            bool allow_negative,
                                            long* out_val)
{
    if (s == nullptr || out_val == nullptr || s[0] == '\0')
    {
        return false;
    }
    size_t start = 0;
    if (allow_negative && s[0] == '-')
    {
        start = 1;
    }
    if (s[start] == '\0')
    {
        return false;
    }
    // Reject leading whitespace, '+', and any non-ASCII-digit character.
    for (size_t i = start; s[i] != '\0'; ++i)
    {
        if (s[i] < '0' || s[i] > '9')
        {
            return false;
        }
    }
    errno = 0;
    char* end = nullptr;
    constexpr int base_decimal = 10;
    long val = strtol(s, &end, base_decimal);
    if (errno != 0 || end == s || *end != '\0')
    {
        return false;
    }
    *out_val = val;
    return true;
}

[[nodiscard]] static bool parse_job_spec(const char* arg, int* out_id)
{
    if (arg == nullptr || out_id == nullptr)
    {
        return false;
    }
    const char* p = (arg[0] == '%') ? arg + 1 : arg;
    long val = 0;
    if (!parse_strict_long(p, false, &val) || val <= 0 || val > INT_MAX)
    {
        return false;
    }
    *out_id = (int)val;
    return true;
}

[[nodiscard]] static enum ShellStatus builtin_cd(shell_context_t* ctx,
                                                 const command_t* cmd)
{
    if (cmd->argc > 2)
    {
        fprintf(stderr, "myshell: cd: too many arguments\n");
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    char old_cwd[SHELL_MAX_PATH] = {};
    bool has_old_cwd = (getcwd(old_cwd, sizeof(old_cwd)) != nullptr);

    const char* target = nullptr;
    bool print_new_dir = false;

    if (cmd->argc == 1)
    {
        target = getenv("HOME");
        if (target == nullptr)
        {
            fprintf(stderr, "myshell: cd: HOME not set\n");
            ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
            return SHELL_OK;
        }
    }
    else if (strcmp(cmd->argv[1], "-") == 0)
    {
        target = getenv("OLDPWD");
        if (target == nullptr)
        {
            fprintf(stderr, "myshell: cd: OLDPWD not set\n");
            ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
            return SHELL_OK;
        }
        print_new_dir = true;
    }
    else
    {
        target = cmd->argv[1];
    }

    if (chdir(target) < 0)
    {
        fprintf(stderr, "myshell: cd: %s: %s\n", target, strerror(errno));
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    if (has_old_cwd)
    {
        (void)setenv("OLDPWD", old_cwd, 1);
    }

    char new_cwd[SHELL_MAX_PATH] = {};
    if (getcwd(new_cwd, sizeof(new_cwd)) != nullptr)
    {
        (void)setenv("PWD", new_cwd, 1);
        if (print_new_dir)
        {
            printf("%s\n", new_cwd);
        }
    }
    else if (print_new_dir)
    {
        printf("%s\n", target);
    }

    ctx->last_exit_code = SHELL_EXIT_OK;
    return SHELL_OK;
}

[[nodiscard]] static enum ShellStatus builtin_pwd(shell_context_t* ctx)
{
    char cwd[SHELL_MAX_PATH] = {};
    if (getcwd(cwd, sizeof(cwd)) == nullptr)
    {
        fprintf(stderr, "myshell: pwd: %s\n", strerror(errno));
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }
    printf("%s\n", cwd);
    ctx->last_exit_code = SHELL_EXIT_OK;
    return SHELL_OK;
}

[[nodiscard]] static enum ShellStatus builtin_export(shell_context_t* ctx,
                                                     const command_t* cmd)
{
    if (cmd->argc == 1)
    {
        if (environ != nullptr)
        {
            for (char** env = environ; *env != nullptr; ++env)
            {
                printf("declare -x %s\n", *env);
            }
        }
        ctx->last_exit_code = SHELL_EXIT_OK;
        return SHELL_OK;
    }

    int status_code = SHELL_EXIT_OK;
    for (size_t i = 1; i < cmd->argc; ++i)
    {
        const char* arg = cmd->argv[i];
        const char* eq = strchr(arg, '=');
        if (eq != nullptr)
        {
            auto key_len = (size_t)(eq - arg);
            if (!is_valid_env_name(arg, key_len))
            {
                fprintf(stderr, "myshell: export: '%s': not a valid identifier\n",
                        arg);
                status_code = SHELL_EXIT_GENERAL_ERR;
                continue;
            }
            auto key = strndup(arg, key_len);
            if (key == nullptr)
            {
                fprintf(stderr, "myshell: export: out of memory\n");
                ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
                return SHELL_ERR_NOMEM;
            }
            if (setenv(key, eq + 1, 1) < 0)
            {
                fprintf(stderr, "myshell: export: %s: %s\n", key,
                        strerror(errno));
                status_code = SHELL_EXIT_GENERAL_ERR;
            }
            free(key);
        }
        else
        {
            size_t key_len = strlen(arg);
            if (!is_valid_env_name(arg, key_len))
            {
                fprintf(stderr, "myshell: export: '%s': not a valid identifier\n",
                        arg);
                status_code = SHELL_EXIT_GENERAL_ERR;
                continue;
            }
            if (getenv(arg) == nullptr && setenv(arg, "", 0) < 0)
            {
                fprintf(stderr, "myshell: export: %s: %s\n", arg,
                        strerror(errno));
                status_code = SHELL_EXIT_GENERAL_ERR;
            }
        }
    }

    ctx->last_exit_code = status_code;
    return SHELL_OK;
}

[[nodiscard]] static enum ShellStatus builtin_unset(shell_context_t* ctx,
                                                    const command_t* cmd)
{
    if (cmd->argc < 2)
    {
        fprintf(stderr, "myshell: unset: usage: unset NAME...\n");
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    int status_code = SHELL_EXIT_OK;
    for (size_t i = 1; i < cmd->argc; ++i)
    {
        const char* name = cmd->argv[i];
        if (!is_valid_env_name(name, strlen(name)))
        {
            fprintf(stderr, "myshell: unset: '%s': not a valid identifier\n",
                    name);
            status_code = SHELL_EXIT_GENERAL_ERR;
            continue;
        }
        if (unsetenv(name) < 0)
        {
            fprintf(stderr, "myshell: unset: %s: %s\n", name, strerror(errno));
            status_code = SHELL_EXIT_GENERAL_ERR;
        }
    }

    ctx->last_exit_code = status_code;
    return SHELL_OK;
}

[[nodiscard]] static enum ShellStatus builtin_jobs(shell_context_t* ctx)
{
    (void)reap_zombies(&ctx->jobs, false);
    job_print_all(&ctx->jobs);
    job_prune_done(&ctx->jobs);
    ctx->last_exit_code = SHELL_EXIT_OK;
    return SHELL_OK;
}

[[nodiscard]] static enum ShellStatus builtin_fg(shell_context_t* ctx,
                                                 const command_t* cmd)
{
    (void)reap_zombies(&ctx->jobs, false);
    job_prune_done(&ctx->jobs);

    job_t* job = nullptr;
    if (cmd->argc == 1)
    {
        job = job_find_most_recent(&ctx->jobs);
    }
    else if (cmd->argc == 2)
    {
        int job_id = 0;
        if (!parse_job_spec(cmd->argv[1], &job_id))
        {
            fprintf(stderr, "myshell: fg: invalid job spec '%s'\n",
                    cmd->argv[1]);
            ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
            return SHELL_OK;
        }
        job = job_find_by_id(&ctx->jobs, job_id);
    }
    else
    {
        fprintf(stderr, "myshell: fg: usage: fg [%%job_id]\n");
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    if (job == nullptr)
    {
        fprintf(stderr, "myshell: fg: no such job\n");
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    printf("%s\n", job->command);
    fflush(stdout);

    memset(job->proc_stopped, 0, sizeof(job->proc_stopped));
    job->stopped_count = 0;
    job->state = JOB_RUNNING;
    job->notified = false;

    (void)shell_set_foreground_pgrp(ctx, job->pgid);
    if (kill(-job->pgid, SIGCONT) < 0 && errno != ESRCH)
    {
        fprintf(stderr, "myshell: fg: kill(SIGCONT): %s\n", strerror(errno));
        (void)shell_set_foreground_pgrp(ctx, ctx->shell_pgid);
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    ctx->last_exit_code = wait_for_foreground_job(
        ctx, job->pgid, job->pids, job->proc_count, job->command, job->job_id);
    return SHELL_OK;
}

[[nodiscard]] static enum ShellStatus builtin_bg(shell_context_t* ctx,
                                                 const command_t* cmd)
{
    (void)reap_zombies(&ctx->jobs, false);
    job_prune_done(&ctx->jobs);

    job_t* job = nullptr;
    if (cmd->argc == 1)
    {
        job = job_find_most_recent(&ctx->jobs);
    }
    else if (cmd->argc == 2)
    {
        int job_id = 0;
        if (!parse_job_spec(cmd->argv[1], &job_id))
        {
            fprintf(stderr, "myshell: bg: invalid job spec '%s'\n",
                    cmd->argv[1]);
            ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
            return SHELL_OK;
        }
        job = job_find_by_id(&ctx->jobs, job_id);
    }
    else
    {
        fprintf(stderr, "myshell: bg: usage: bg [%%job_id]\n");
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    if (job == nullptr)
    {
        fprintf(stderr, "myshell: bg: no such job\n");
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    if (job->state == JOB_RUNNING)
    {
        printf("myshell: bg: job %d already in background\n", job->job_id);
        ctx->last_exit_code = SHELL_EXIT_OK;
        return SHELL_OK;
    }

    if (kill(-job->pgid, SIGCONT) < 0)
    {
        fprintf(stderr, "myshell: bg: kill(SIGCONT): %s\n", strerror(errno));
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    memset(job->proc_stopped, 0, sizeof(job->proc_stopped));
    job->stopped_count = 0;
    job->state = JOB_RUNNING;
    job->notified = false;
    printf("[%d] %s &\n", job->job_id, job->command);
    ctx->last_exit_code = SHELL_EXIT_OK;
    return SHELL_OK;
}

[[nodiscard]] static enum ShellStatus builtin_help(shell_context_t* ctx)
{
    printf(
        "myshell (Linux-Craft Stage 3 C23 Mini-Shell)\n"
        "\n"
        "Built-in commands:\n"
        "  cd [dir|-]        Change working directory ($HOME or $OLDPWD)\n"
        "  pwd               Print current working directory\n"
        "  export [K[=V]...] Display or set environment variables\n"
        "  unset NAME...     Remove environment variables\n"
        "  jobs              List active background and stopped jobs\n"
        "  fg [%%id]          Resume a job in the foreground\n"
        "  bg [%%id]          Resume a stopped job in the background\n"
        "  help              Show this help summary\n"
        "  exit [code]       Exit myshell with optional status code\n"
        "\n"
        "Operators:\n"
        "  cmd1 | cmd2       Connect stdout of cmd1 to stdin of cmd2\n"
        "  cmd < file        Redirect standard input from file\n"
        "  cmd > file        Redirect standard output (truncate)\n"
        "  cmd >> file       Redirect standard output (append)\n"
        "  cmd &             Run pipeline in the background\n");
    ctx->last_exit_code = SHELL_EXIT_OK;
    return SHELL_OK;
}

[[nodiscard]] static enum ShellStatus builtin_exit(shell_context_t* ctx,
                                                   const command_t* cmd)
{
    if (cmd->argc > 2)
    {
        fprintf(stderr, "myshell: exit: too many arguments\n");
        ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
        return SHELL_OK;
    }

    int code = ctx->last_exit_code;
    if (cmd->argc == 2)
    {
        long val = 0;
        if (!parse_strict_long(cmd->argv[1], true, &val))
        {
            fprintf(stderr, "myshell: exit: %s: numeric argument required\n",
                    cmd->argv[1]);
            ctx->last_exit_code = SHELL_EXIT_SYNTAX_ERR;
            ctx->should_exit = true;
            return SHELL_EXIT_REQUESTED;
        }
        constexpr int exit_mask = 0xFF;
        code = (int)(val & exit_mask);
    }

    ctx->last_exit_code = code;
    ctx->should_exit = true;
    return SHELL_EXIT_REQUESTED;
}

[[nodiscard]] bool is_builtin_command(const char* name)
{
    if (name == nullptr)
    {
        return false;
    }
    static const char* const builtins[] = {
        "cd", "pwd", "export", "unset", "jobs", "fg", "bg", "help", "exit",
    };
    for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); ++i)
    {
        if (strcmp(name, builtins[i]) == 0)
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]] enum ShellStatus run_builtin(shell_context_t* ctx,
                                           const command_t* cmd)
{
    if (ctx == nullptr || cmd == nullptr || cmd->argc == 0 ||
        cmd->argv == nullptr || cmd->argv[0] == nullptr)
    {
        return SHELL_ERR_SYNTAX;
    }

    const char* name = cmd->argv[0];
    if (strcmp(name, "cd") == 0)
    {
        return builtin_cd(ctx, cmd);
    }
    if (strcmp(name, "pwd") == 0)
    {
        return builtin_pwd(ctx);
    }
    if (strcmp(name, "export") == 0)
    {
        return builtin_export(ctx, cmd);
    }
    if (strcmp(name, "unset") == 0)
    {
        return builtin_unset(ctx, cmd);
    }
    if (strcmp(name, "jobs") == 0)
    {
        return builtin_jobs(ctx);
    }
    if (strcmp(name, "fg") == 0)
    {
        return builtin_fg(ctx, cmd);
    }
    if (strcmp(name, "bg") == 0)
    {
        return builtin_bg(ctx, cmd);
    }
    if (strcmp(name, "help") == 0)
    {
        return builtin_help(ctx);
    }
    if (strcmp(name, "exit") == 0)
    {
        return builtin_exit(ctx, cmd);
    }
    return SHELL_ERR_EXEC;
}
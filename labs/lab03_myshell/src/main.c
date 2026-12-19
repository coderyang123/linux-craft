#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "exec.h"
#include "jobs.h"
#include "parser.h"
#include "shell.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_sigchld_pending = 0;

static void on_sigchld(int)
{
    g_sigchld_pending = 1;
}

static void setup_shell_signals(bool interactive)
{
    struct sigaction chld_sa = {};
    chld_sa.sa_handler = on_sigchld;
    sigemptyset(&chld_sa.sa_mask);
    chld_sa.sa_flags = 0;
    if (sigaction(SIGCHLD, &chld_sa, nullptr) < 0)
    {
        fprintf(stderr, "myshell: sigaction(SIGCHLD): %s\n", strerror(errno));
    }

    if (!interactive)
    {
        return;
    }

    // Ignore interactive job-control signals in the shell itself;
    // child processes restore SIG_DFL immediately after fork().
    static constexpr int ignored_signals[] = {
        SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU,
    };
    struct sigaction ign_sa = {};
    ign_sa.sa_handler = SIG_IGN;
    sigemptyset(&ign_sa.sa_mask);

    for (size_t i = 0; i < sizeof(ignored_signals) / sizeof(ignored_signals[0]);
         ++i)
    {
        if (sigaction(ignored_signals[i], &ign_sa, nullptr) < 0)
        {
            fprintf(stderr, "myshell: sigaction(%d): %s\n", ignored_signals[i],
                    strerror(errno));
        }
    }
}

static void init_interactive_terminal(shell_context_t* ctx)
{
    if (!ctx->is_interactive)
    {
        return;
    }

    // Place shell in its own process group (EPERM is expected if already a
    // session leader, in which case getpgrp() is already getpid()).
    if (setpgid(0, 0) < 0 && errno != EPERM)
    {
        fprintf(stderr, "myshell: setpgid: %s\n", strerror(errno));
    }
    ctx->shell_pgid = getpgrp();

    // Claim foreground terminal control for the shell process group
    if (tcsetpgrp(ctx->tty_fd, ctx->shell_pgid) < 0 && errno != ENOTTY &&
        errno != EPERM)
    {
        fprintf(stderr, "myshell: tcsetpgrp: %s\n", strerror(errno));
    }
}

static void print_prompt()
{
    char cwd[SHELL_MAX_PATH] = {};
    const char* dir = (getcwd(cwd, sizeof(cwd)) != nullptr) ? cwd : "?";
    printf("myshell:%s$ ", dir);
    fflush(stdout);
}

int main()
{
    shell_context_t ctx = {};
    shell_context_init(&ctx);
    setup_shell_signals(ctx.is_interactive);
    init_interactive_terminal(&ctx);

    char* line = nullptr;
    size_t line_cap = 0;

    for (;;)
    {
        if (g_sigchld_pending != 0 || ctx.jobs.active_count > 0)
        {
            g_sigchld_pending = 0;
            (void)reap_zombies(&ctx.jobs, ctx.is_interactive);
            if (!ctx.is_interactive)
            {
                job_prune_done(&ctx.jobs);
            }
        }

        if (ctx.is_interactive)
        {
            print_prompt();
        }

        errno = 0;
        auto nread = getline(&line, &line_cap, stdin);
        if (nread < 0)
        {
            if (errno == EINTR && !feof(stdin))
            {
                clearerr(stdin);
                continue;
            }
            if (ctx.is_interactive)
            {
                putchar('\n');
            }
            break;
        }

        if ((size_t)nread >= SHELL_MAX_LINE)
        {
            fprintf(stderr, "myshell: input line exceeds %zu bytes\n",
                    SHELL_MAX_LINE);
            ctx.last_exit_code = SHELL_EXIT_SYNTAX_ERR;
            continue;
        }

        if (memchr(line, '\0', (size_t)nread) != nullptr)
        {
            fprintf(stderr, "myshell: syntax error: embedded NUL byte in input\n");
            ctx.last_exit_code = SHELL_EXIT_SYNTAX_ERR;
            continue;
        }

        pipeline_t pipeline = {};
        char err_buf[SHELL_MAX_ERRMSG] = {};
        auto parse_status =
            pipeline_parse(line, &pipeline, err_buf, sizeof(err_buf));

        if (parse_status == SHELL_EMPTY)
        {
            continue;
        }
        if (parse_status != SHELL_OK)
        {
            fprintf(stderr, "myshell: syntax error: %s\n", err_buf);
            ctx.last_exit_code = SHELL_EXIT_SYNTAX_ERR;
            continue;
        }

        auto exec_status = execute_pipeline(&ctx, &pipeline);
        pipeline_free(&pipeline);

        if (exec_status == SHELL_EXIT_REQUESTED || ctx.should_exit)
        {
            break;
        }
    }

    free(line);
    (void)reap_zombies(&ctx.jobs, false);
    return ctx.last_exit_code;
}
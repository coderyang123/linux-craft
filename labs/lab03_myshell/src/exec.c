#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "exec.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

void shell_context_init(shell_context_t* ctx)
{
    if (ctx == nullptr)
    {
        return;
    }
    *ctx = (shell_context_t)
    {
    };
    job_table_init(&ctx->jobs);
    ctx->tty_fd = STDIN_FILENO;
    ctx->is_interactive = (isatty(ctx->tty_fd) == 1);
    ctx->shell_pgid = getpgrp();
}

static void reset_child_signals()
{
    static constexpr int signals[] = {
        SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGCHLD, SIGPIPE,
    };
    struct sigaction sa = {};
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
    {
        (void)sigaction(signals[i], &sa, nullptr);
    }
}

[[nodiscard]] static bool redirect_fd(int src_fd, int target_fd)
{
    if (src_fd != target_fd)
    {
        if (dup2(src_fd, target_fd) < 0)
        {
            int saved_errno = errno;
            (void)close(src_fd);
            errno = saved_errno;
            return false;
        }
        (void)close(src_fd);
    }
    else
    {
        int flags = fcntl(target_fd, F_GETFD);
        if (flags >= 0)
        {
            (void)fcntl(target_fd, F_SETFD, flags & ~FD_CLOEXEC);
        }
    }
    return true;
}

[[nodiscard]] static bool apply_redirections(const command_t* cmd)
{
    if (cmd->input_file != nullptr)
    {
        int in_fd = open(cmd->input_file, O_RDONLY | O_CLOEXEC);
        if (in_fd < 0)
        {
            fprintf(stderr, "myshell: %s: %s\n", cmd->input_file,
                    strerror(errno));
            return false;
        }
        if (!redirect_fd(in_fd, STDIN_FILENO))
        {
            fprintf(stderr, "myshell: dup2(%s -> stdin): %s\n",
                    cmd->input_file, strerror(errno));
            return false;
        }
    }

    if (cmd->output_file != nullptr)
    {
        int flags = O_WRONLY | O_CREAT | O_CLOEXEC;
        flags |= (cmd->output_mode == REDIR_APPEND) ? O_APPEND : O_TRUNC;
        int out_fd = open(cmd->output_file, flags, SHELL_FILE_MODE);
        if (out_fd < 0)
        {
            fprintf(stderr, "myshell: %s: %s\n", cmd->output_file,
                    strerror(errno));
            return false;
        }
        if (!redirect_fd(out_fd, STDOUT_FILENO))
        {
            fprintf(stderr, "myshell: dup2(%s -> stdout): %s\n",
                    cmd->output_file, strerror(errno));
            return false;
        }
    }

    return true;
}

[[nodiscard]] static enum ShellStatus
execute_single_builtin(shell_context_t* ctx, const command_t* cmd)
{
    bool has_in = (cmd->input_file != nullptr);
    bool has_out = (cmd->output_file != nullptr);
    int saved_stdin = -1;
    int saved_stdout = -1;

    constexpr int min_saved_fd = 3;
    if (has_in)
    {
        saved_stdin = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, min_saved_fd);
        if (saved_stdin < 0)
        {
            fprintf(stderr, "myshell: failed to save stdin: %s\n",
                    strerror(errno));
            ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
            return SHELL_ERR_IO;
        }
    }
    if (has_out)
    {
        saved_stdout = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, min_saved_fd);
        if (saved_stdout < 0)
        {
            fprintf(stderr, "myshell: failed to save stdout: %s\n",
                    strerror(errno));
            if (saved_stdin >= 0)
            {
                (void)close(saved_stdin);
            }
            ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
            return SHELL_ERR_IO;
        }
    }

    enum ShellStatus status = SHELL_OK;
    if (has_in || has_out)
    {
        fflush(stdout);
        fflush(stderr);
        if (!apply_redirections(cmd))
        {
            ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
            status = SHELL_ERR_IO;
        }
        else
        {
            status = run_builtin(ctx, cmd);
            fflush(stdout);
            fflush(stderr);
        }
    }
    else
    {
        status = run_builtin(ctx, cmd);
    }

    if (saved_stdin >= 0)
    {
        (void)dup2(saved_stdin, STDIN_FILENO);
        (void)close(saved_stdin);
    }
    if (saved_stdout >= 0)
    {
        (void)dup2(saved_stdout, STDOUT_FILENO);
        (void)close(saved_stdout);
    }

    return status;
}

[[nodiscard]] int wait_for_foreground_job(shell_context_t* ctx,
                                          pid_t pgid,
                                          pid_t* pids,
                                          size_t proc_count,
                                          const char* command,
                                          int existing_job_id)
{
    size_t remaining = 0;
    pid_t last_pid = 0;
    for (size_t i = 0; i < proc_count; ++i)
    {
        if (pids[i] > 0)
        {
            remaining++;
            last_pid = pids[i];
        }
    }

    if (ctx->is_interactive && pgid > 0)
    {
        (void)tcsetpgrp(ctx->tty_fd, pgid);
    }

    int exit_code = SHELL_EXIT_OK;
    bool has_last_stage_code = false;
    bool stopped = false;

    while (remaining > 0)
    {
        int status = 0;
        auto wpid = waitpid(-pgid, &status, WUNTRACED);
        if (wpid < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            if (errno == ECHILD)
            {
                break;
            }
            fprintf(stderr, "myshell: waitpid: %s\n", strerror(errno));
            exit_code = SHELL_EXIT_GENERAL_ERR;
            break;
        }

        if (WIFSTOPPED(status))
        {
            stopped = true;
            exit_code = SHELL_EXIT_SIGNAL_BASE + WSTOPSIG(status);
            if (existing_job_id > 0)
            {
                auto existing = job_find_by_id(&ctx->jobs, existing_job_id);
                if (existing != nullptr)
                {
                    existing->state = JOB_STOPPED;
                    existing->alive_count = remaining;
                    existing->notified = true;
                    printf("\n[%d] %-8s (pgid=%ld)  %s\n", existing->job_id,
                           job_state_name(existing->state), (long)existing->pgid,
                           existing->command);
                }
            }
            else
            {
                int jid = job_add(&ctx->jobs, pgid, pids, proc_count,
                                  JOB_STOPPED, command);
                if (jid > 0)
                {
                    printf("\n[%d] %-8s (pgid=%ld)  %s\n", jid,
                           job_state_name(JOB_STOPPED), (long)pgid,
                           (command != nullptr) ? command : "");
                }
                else
                {
                    fprintf(stderr,
                            "\nmyshell: job table full; stopped pgid=%ld\n",
                            (long)pgid);
                }
            }
            break;
        }

        if (WIFEXITED(status) || WIFSIGNALED(status))
        {
            int code = WIFEXITED(status)
                           ? WEXITSTATUS(status)
                           : (SHELL_EXIT_SIGNAL_BASE + WTERMSIG(status));
            if (wpid == last_pid)
            {
                exit_code = code;
                has_last_stage_code = true;
            }
            else if (!has_last_stage_code)
            {
                exit_code = code;
            }
            if (WIFSIGNALED(status) && WTERMSIG(status) == SIGINT &&
                ctx->is_interactive && wpid == last_pid)
            {
                putchar('\n');
            }
            for (size_t i = 0; i < proc_count; ++i)
            {
                if (pids[i] == wpid)
                {
                    pids[i] = 0;
                    remaining--;
                    break;
                }
            }
        }
    }

    if (!stopped && existing_job_id > 0)
    {
        (void)job_remove(&ctx->jobs, existing_job_id);
    }

    if (ctx->is_interactive)
    {
        (void)tcsetpgrp(ctx->tty_fd, ctx->shell_pgid);
    }

    return exit_code;
}

[[nodiscard]] enum ShellStatus execute_pipeline(shell_context_t* ctx,
                                                const pipeline_t* pipeline)
{
    if (ctx == nullptr || pipeline == nullptr || pipeline->count == 0)
    {
        return SHELL_EMPTY;
    }

    // Single non-background built-in runs directly in the parent shell process
    if (pipeline->count == 1 && !pipeline->background &&
        pipeline->commands[0].argc > 0 &&
        is_builtin_command(pipeline->commands[0].argv[0]))
    {
        return execute_single_builtin(ctx, &pipeline->commands[0]);
    }

    size_t stage_count = pipeline->count;
    pid_t pids[SHELL_MAX_COMMANDS] = {};
    size_t forked_count = 0;
    pid_t pgid = 0;
    int prev_read_fd = -1;

    for (size_t i = 0; i < stage_count; ++i)
    {
        auto const cmd = &pipeline->commands[i];
        int pipe_fds[2] = {-1, -1};
        bool has_next = (i + 1 < stage_count);

        if (has_next)
        {
            if (pipe2(pipe_fds, O_CLOEXEC) < 0)
            {
                fprintf(stderr, "myshell: pipe2: %s\n", strerror(errno));
                if (prev_read_fd >= 0)
                {
                    (void)close(prev_read_fd);
                }
                if (pgid > 0)
                {
                    (void)kill(-pgid, SIGTERM);
                    for (size_t j = 0; j < forked_count; ++j)
                    {
                        while (waitpid(pids[j], nullptr, 0) < 0 &&
                            errno == EINTR)
                        {
                        }
                    }
                }
                ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
                return SHELL_ERR_EXEC;
            }
        }

        // Flush stdio buffers before fork so buffered output is not duplicated
        fflush(stdout);
        fflush(stderr);

        auto pid = fork();
        if (pid < 0)
        {
            fprintf(stderr, "myshell: fork: %s\n", strerror(errno));
            if (prev_read_fd >= 0)
            {
                (void)close(prev_read_fd);
            }
            if (has_next)
            {
                (void)close(pipe_fds[0]);
                (void)close(pipe_fds[1]);
            }
            if (pgid > 0)
            {
                (void)kill(-pgid, SIGTERM);
                for (size_t j = 0; j < forked_count; ++j)
                {
                    while (waitpid(pids[j], nullptr, 0) < 0 &&
                        errno == EINTR)
                    {
                    }
                }
            }
            ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
            return SHELL_ERR_EXEC;
        }

        if (pid == 0)
        {
            // Child process
            pid_t child_pgid = (pgid == 0) ? getpid() : pgid;
            (void)setpgid(0, child_pgid);
            reset_child_signals();

            if (prev_read_fd >= 0)
            {
                if (!redirect_fd(prev_read_fd, STDIN_FILENO))
                {
                    fprintf(stderr, "myshell: dup2 pipe stdin: %s\n",
                            strerror(errno));
                    _exit(SHELL_EXIT_CANNOT_EXEC);
                }
            }

            if (has_next)
            {
                (void)close(pipe_fds[0]);
                if (!redirect_fd(pipe_fds[1], STDOUT_FILENO))
                {
                    fprintf(stderr, "myshell: dup2 pipe stdout: %s\n",
                            strerror(errno));
                    _exit(SHELL_EXIT_CANNOT_EXEC);
                }
            }

            if (!apply_redirections(cmd))
            {
                _exit(SHELL_EXIT_GENERAL_ERR);
            }

            if (is_builtin_command(cmd->argv[0]))
            {
                (void)run_builtin(ctx, cmd);
                fflush(stdout);
                fflush(stderr);
                _exit(ctx->last_exit_code);
            }

            execvp(cmd->argv[0], cmd->argv);
            int exec_err = errno;
            fprintf(stderr, "myshell: %s: %s\n", cmd->argv[0],
                    strerror(exec_err));
            _exit((exec_err == ENOENT)
                      ? SHELL_EXIT_NOT_FOUND
                      : SHELL_EXIT_CANNOT_EXEC);
        }

        // Parent process
        if (pgid == 0)
        {
            pgid = pid;
        }
        // Set pgid in parent too to eliminate the fork/exec race condition
        (void)setpgid(pid, pgid);
        pids[forked_count++] = pid;

        if (prev_read_fd >= 0)
        {
            (void)close(prev_read_fd);
            prev_read_fd = -1;
        }
        if (has_next)
        {
            // Mandatory: close write end in parent so reader observes EOF
            (void)close(pipe_fds[1]);
            prev_read_fd = pipe_fds[0];
        }
    }

    if (prev_read_fd >= 0)
    {
        (void)close(prev_read_fd);
    }

    if (pipeline->background)
    {
        int jid = job_add(&ctx->jobs, pgid, pids, forked_count, JOB_RUNNING,
                          pipeline->raw_line);
        if (jid < 0)
        {
            fprintf(stderr, "myshell: job table full (pgid=%ld)\n", (long)pgid);
            ctx->last_exit_code = SHELL_EXIT_GENERAL_ERR;
            return SHELL_ERR_JOB;
        }
        if (ctx->is_interactive)
        {
            printf("[%d] %ld\n", jid, (long)pgid);
        }
        ctx->last_exit_code = SHELL_EXIT_OK;
        return SHELL_OK;
    }

    ctx->last_exit_code = wait_for_foreground_job(
        ctx, pgid, pids, forked_count, pipeline->raw_line, 0);
    return SHELL_OK;
}

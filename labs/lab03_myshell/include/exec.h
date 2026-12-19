#ifndef MYSHELL_EXEC_H
#define MYSHELL_EXEC_H

#include "jobs.h"
#include "parser.h"
#include "shell.h"

#include <stddef.h>
#include <sys/types.h>

typedef struct
{
    job_table_t jobs;
    pid_t shell_pgid;
    int tty_fd;
    bool is_interactive;
    bool should_exit;
    int last_exit_code;
} shell_context_t;

void shell_context_init(shell_context_t* ctx);

bool shell_set_foreground_pgrp(const shell_context_t* ctx, pid_t pgid);

[[nodiscard]] bool is_builtin_command(const char* name);

[[nodiscard]] enum ShellStatus run_builtin(shell_context_t* ctx,
                                           const command_t* cmd);

[[nodiscard]] enum ShellStatus execute_pipeline(shell_context_t* ctx,
                                                const pipeline_t* pipeline);

[[nodiscard]] int wait_for_foreground_job(shell_context_t* ctx,
                                          pid_t pgid,
                                          pid_t* pids,
                                          size_t proc_count,
                                          const char* command,
                                          int existing_job_id);

#endif // MYSHELL_EXEC_H
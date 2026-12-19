#ifndef MYSHELL_JOBS_H
#define MYSHELL_JOBS_H

#include "shell.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

enum JobState : uint8_t
{
    JOB_RUNNING = 0,
    JOB_STOPPED,
    JOB_DONE,
};

typedef struct
{
    int job_id;
    pid_t pgid;
    pid_t pids[SHELL_MAX_COMMANDS];
    bool proc_stopped[SHELL_MAX_COMMANDS];
    pid_t last_pid;
    size_t proc_count;
    size_t alive_count;
    size_t stopped_count;
    enum JobState state;
    int exit_code;
    bool in_use;
    bool notified;
    char command[SHELL_MAX_JOB_CMD];
} job_t;

typedef struct
{
    job_t entries[SHELL_MAX_JOBS];
    size_t active_count;
    int next_job_id;
} job_table_t;

void job_table_init(job_table_t* table);

[[nodiscard]] const char* job_state_name(enum JobState state);

[[nodiscard]] int job_add(job_table_t* table,
                          pid_t pgid,
                          const pid_t* pids,
                          size_t proc_count,
                          enum JobState initial_state,
                          const char* command);

[[nodiscard]] job_t* job_find_by_id(job_table_t* table, int job_id);
[[nodiscard]] job_t* job_find_by_pgid(job_table_t* table, pid_t pgid);
[[nodiscard]] job_t* job_find_by_pid(job_table_t* table, pid_t pid);
[[nodiscard]] job_t* job_find_most_recent(job_table_t* table);

bool job_remove(job_table_t* table, int job_id);
void job_print_all(const job_table_t* table);
void job_prune_done(job_table_t* table);

size_t reap_zombies(job_table_t* table, bool notify_user);

#endif // MYSHELL_JOBS_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "jobs.h"

#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>

void job_table_init(job_table_t* table)
{
    if (table == nullptr)
    {
        return;
    }
    *table = (job_table_t)
    {
    };
    table->next_job_id = 1;
}

[[nodiscard]] const char* job_state_name(enum JobState state)
{
    switch (state)
    {
    case JOB_RUNNING:
        return "Running";
    case JOB_STOPPED:
        return "Stopped";
    case JOB_DONE:
        return "Done";
    }
    return "Unknown";
}

[[nodiscard]] int job_add(job_table_t* table,
                          pid_t pgid,
                          const pid_t* pids,
                          size_t proc_count,
                          enum JobState initial_state,
                          const char* command)
{
    if (table == nullptr || pgid <= 0 || proc_count == 0)
    {
        return -1;
    }

    job_t* slot = nullptr;
    for (size_t i = 0; i < SHELL_MAX_JOBS; ++i)
    {
        if (!table->entries[i].in_use)
        {
            slot = &table->entries[i];
            break;
        }
    }
    if (slot == nullptr)
    {
        return -1;
    }

    *slot = (job_t)
    {
    };
    slot->job_id = table->next_job_id++;
    slot->pgid = pgid;
    slot->state = initial_state;
    slot->in_use = true;
    slot->notified = (initial_state == JOB_STOPPED);

    size_t limit =
        (proc_count > SHELL_MAX_COMMANDS) ? SHELL_MAX_COMMANDS : proc_count;
    size_t alive = 0;
    if (pids != nullptr)
    {
        for (size_t i = 0; i < limit; ++i)
        {
            slot->pids[i] = pids[i];
            if (pids[i] > 0)
            {
                alive++;
            }
        }
        slot->proc_count = limit;
        slot->alive_count = alive;
        slot->last_pid = (limit > 0) ? pids[limit - 1] : 0;
    }
    else
    {
        slot->pids[0] = pgid;
        slot->proc_count = 1;
        slot->alive_count = 1;
        slot->last_pid = pgid;
    }

    (void)snprintf(slot->command, sizeof(slot->command), "%s",
                   (command != nullptr) ? command : "");

    table->active_count++;
    return slot->job_id;
}

[[nodiscard]] job_t* job_find_by_id(job_table_t* table, int job_id)
{
    if (table == nullptr || job_id <= 0)
    {
        return nullptr;
    }
    for (size_t i = 0; i < SHELL_MAX_JOBS; ++i)
    {
        if (table->entries[i].in_use && table->entries[i].job_id == job_id)
        {
            return &table->entries[i];
        }
    }
    return nullptr;
}

[[nodiscard]] job_t* job_find_by_pgid(job_table_t* table, pid_t pgid)
{
    if (table == nullptr || pgid <= 0)
    {
        return nullptr;
    }
    for (size_t i = 0; i < SHELL_MAX_JOBS; ++i)
    {
        if (table->entries[i].in_use && table->entries[i].pgid == pgid)
        {
            return &table->entries[i];
        }
    }
    return nullptr;
}

[[nodiscard]] job_t* job_find_by_pid(job_table_t* table, pid_t pid)
{
    if (table == nullptr || pid <= 0)
    {
        return nullptr;
    }
    for (size_t i = 0; i < SHELL_MAX_JOBS; ++i)
    {
        auto job = &table->entries[i];
        if (!job->in_use)
        {
            continue;
        }
        for (size_t j = 0; j < job->proc_count; ++j)
        {
            if (job->pids[j] == pid)
            {
                return job;
            }
        }
    }
    return nullptr;
}

[[nodiscard]] job_t* job_find_most_recent(job_table_t* table)
{
    if (table == nullptr)
    {
        return nullptr;
    }
    job_t* best = nullptr;
    for (size_t i = 0; i < SHELL_MAX_JOBS; ++i)
    {
        auto job = &table->entries[i];
        if (!job->in_use || job->state == JOB_DONE)
        {
            continue;
        }
        if (best == nullptr || job->job_id > best->job_id)
        {
            best = job;
        }
    }
    return best;
}

bool job_remove(job_table_t* table, int job_id)
{
    if (table == nullptr || job_id <= 0)
    {
        return false;
    }
    auto job = job_find_by_id(table, job_id);
    if (job == nullptr)
    {
        return false;
    }
    *job = (job_t)
    {
    };
    if (table->active_count > 0)
    {
        table->active_count--;
    }
    if (table->active_count == 0)
    {
        table->next_job_id = 1;
    }
    return true;
}

void job_print_all(const job_table_t* table)
{
    if (table == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < SHELL_MAX_JOBS; ++i)
    {
        auto const job = &table->entries[i];
        if (!job->in_use)
        {
            continue;
        }
        printf("[%d] %-8s (pgid=%ld)  %s\n", job->job_id,
               job_state_name(job->state), (long)job->pgid, job->command);
    }
}

void job_prune_done(job_table_t* table)
{
    if (table == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < SHELL_MAX_JOBS; ++i)
    {
        auto job = &table->entries[i];
        if (job->in_use && job->state == JOB_DONE)
        {
            int id = job->job_id;
            (void)job_remove(table, id);
        }
    }
}

size_t reap_zombies(job_table_t* table, bool notify_user)
{
    size_t reaped_events = 0;

    for (;;)
    {
        int status = 0;
        auto pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED);
        if (pid < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }
        if (pid == 0)
        {
            break;
        }
        reaped_events++;

        if (table == nullptr)
        {
            continue;
        }

        auto job = job_find_by_pid(table, pid);
        if (job == nullptr)
        {
            job = job_find_by_pgid(table, pid);
        }
        if (job == nullptr)
        {
            continue;
        }

        if (WIFEXITED(status) || WIFSIGNALED(status))
        {
            for (size_t j = 0; j < job->proc_count; ++j)
            {
                if (job->pids[j] == pid)
                {
                    job->pids[j] = 0;
                    if (job->proc_stopped[j])
                    {
                        job->proc_stopped[j] = false;
                        if (job->stopped_count > 0)
                        {
                            job->stopped_count--;
                        }
                    }
                    if (job->alive_count > 0)
                    {
                        job->alive_count--;
                    }
                    break;
                }
            }
            if (pid == job->last_pid)
            {
                if (WIFEXITED(status))
                {
                    job->exit_code = WEXITSTATUS(status);
                }
                else
                {
                    job->exit_code = SHELL_EXIT_SIGNAL_BASE + WTERMSIG(status);
                }
            }
            if (job->alive_count == 0)
            {
                job->state = JOB_DONE;
                job->notified = false;
            }
        }
        else if (WIFSTOPPED(status))
        {
            for (size_t j = 0; j < job->proc_count; ++j)
            {
                if (job->pids[j] == pid && !job->proc_stopped[j])
                {
                    job->proc_stopped[j] = true;
                    job->stopped_count++;
                    break;
                }
            }
            if (job->state != JOB_STOPPED)
            {
                job->state = JOB_STOPPED;
                job->notified = false;
            }
        }
        else if (WIFCONTINUED(status))
        {
            for (size_t j = 0; j < job->proc_count; ++j)
            {
                if (job->pids[j] == pid && job->proc_stopped[j])
                {
                    job->proc_stopped[j] = false;
                    if (job->stopped_count > 0)
                    {
                        job->stopped_count--;
                    }
                    break;
                }
            }
            if (job->state != JOB_RUNNING)
            {
                job->state = JOB_RUNNING;
                job->notified = false;
            }
        }
    }

    if (table != nullptr && notify_user)
    {
        for (size_t i = 0; i < SHELL_MAX_JOBS; ++i)
        {
            auto job = &table->entries[i];
            if (!job->in_use)
            {
                continue;
            }
            if (job->state == JOB_DONE)
            {
                printf("[%d] %-8s (exit=%d)  %s\n", job->job_id,
                       job_state_name(job->state), job->exit_code,
                       job->command);
                int id = job->job_id;
                (void)job_remove(table, id);
            }
            else if (job->state == JOB_STOPPED && !job->notified)
            {
                printf("[%d] %-8s (pgid=%ld)  %s\n", job->job_id,
                       job_state_name(job->state), (long)job->pgid,
                       job->command);
                job->notified = true;
            }
        }
    }

    return reaped_events;
}
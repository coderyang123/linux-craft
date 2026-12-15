#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "shm_logger.h"
#include "shm_ring.h"

#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static constexpr uint32_t PRODUCER_COUNT = 4U;
static constexpr uint32_t MSGS_PER_PRODUCER = 2'000U;
static constexpr uint32_t TOTAL_EXPECTED_MSGS = PRODUCER_COUNT * MSGS_PER_PRODUCER;
static constexpr uint64_t TEST_TIMEOUT_SEC = 15ULL;

static void build_unique_shm_name(char* buf, size_t buf_size, const char* tag)
{
    snprintf(buf, buf_size, "/craft_shm_%s_%d", tag, (int)getpid());
}

[[nodiscard]] static uint64_t now_monotonic_sec()
{
    struct timespec ts = {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    {
        return 0U;
    }
    return (uint64_t)ts.tv_sec;
}

[[nodiscard]] static bool verify_shm_unlinked(const char* shm_name)
{
    errno = 0;
    auto probe = shm_ring_open(shm_name);
    if (probe != nullptr)
    {
        shm_ring_close(probe, true);
        fprintf(stderr, "[FAIL] shm segment '%s' still exists after unlink\n", shm_name);
        return false;
    }
    if (errno != ENOENT)
    {
        fprintf(
            stderr,
            "[FAIL] expected ENOENT after unlink of '%s', got errno=%d (%s)\n",
            shm_name, errno, strerror(errno));
        return false;
    }
    return true;
}

[[nodiscard]] static bool test_single_process_fifo_and_backpressure()
{
    char shm_name[SHM_NAME_MAX_LEN] = {};
    build_unique_shm_name(shm_name, sizeof(shm_name), "fifo");

    auto ring = shm_ring_create(shm_name);
    if (ring == nullptr)
    {
        fprintf(stderr, "[FAIL] shm_ring_create failed: %s\n", strerror(errno));
        return false;
    }

    for (uint32_t i = 0U; i < SHM_RING_CAPACITY; ++i)
    {
        shm_log_entry_t entry = {};
        entry.timestamp_ns = 1'000ULL + (uint64_t)i;
        entry.pid = (int32_t)getpid();
        entry.level = (uint8_t)(i % 5U);
        auto n = snprintf(entry.msg, sizeof(entry.msg), "fifo-msg-%" PRIu32, i);
        entry.msg_len = (uint16_t)n;

        if (!shm_ring_try_push(ring, &entry))
        {
            fprintf(stderr, "[FAIL] unexpected full ring at index %" PRIu32 "\n", i);
            shm_ring_close(ring, true);
            return false;
        }
    }

    constexpr uint32_t extra_drops = 10U;
    for (uint32_t i = 0U; i < extra_drops; ++i)
    {
        shm_log_entry_t overflow_entry = {};
        overflow_entry.timestamp_ns = 999'999ULL;
        overflow_entry.pid = (int32_t)getpid();
        overflow_entry.level = (uint8_t)SHM_LOG_WARN;
        overflow_entry.msg_len = 4U;
        memcpy(overflow_entry.msg, "drop", 5U);

        if (shm_ring_try_push(ring, &overflow_entry))
        {
            fprintf(stderr, "[FAIL] expected push failure when ring is full\n");
            shm_ring_close(ring, true);
            return false;
        }
    }

    if (shm_ring_dropped(ring) != extra_drops)
    {
        fprintf(
            stderr,
            "[FAIL] expected dropped_count=%" PRIu32 ", got %" PRIu64 "\n",
            extra_drops, shm_ring_dropped(ring));
        shm_ring_close(ring, true);
        return false;
    }

    for (uint32_t i = 0U; i < SHM_RING_CAPACITY; ++i)
    {
        shm_log_entry_t out = {};
        if (!shm_ring_try_pop(ring, &out))
        {
            fprintf(stderr, "[FAIL] unexpected empty ring at index %" PRIu32 "\n", i);
            shm_ring_close(ring, true);
            return false;
        }

        char expected[64] = {};
        auto expected_len = snprintf(expected, sizeof(expected), "fifo-msg-%" PRIu32, i);
        if (out.timestamp_ns != (1'000ULL + (uint64_t)i) ||
            out.pid != (int32_t)getpid() ||
            out.level != (uint8_t)(i % 5U) ||
            out.msg_len != (uint16_t)expected_len ||
            strcmp(out.msg, expected) != 0)
        {
            fprintf(stderr, "[FAIL] corrupted FIFO payload at index %" PRIu32 "\n", i);
            shm_ring_close(ring, true);
            return false;
        }
    }

    shm_log_entry_t empty_check = {};
    if (shm_ring_try_pop(ring, &empty_check))
    {
        fprintf(stderr, "[FAIL] expected empty ring after full drain\n");
        shm_ring_close(ring, true);
        return false;
    }

    shm_ring_close(ring, true);
    if (!verify_shm_unlinked(shm_name))
    {
        return false;
    }

    printf("[PASS] test_single_process_fifo_and_backpressure\n");
    return true;
}

[[nodiscard]] static bool test_ring_wraparound()
{
    char shm_name[SHM_NAME_MAX_LEN] = {};
    build_unique_shm_name(shm_name, sizeof(shm_name), "wrap");

    auto ring = shm_ring_create(shm_name);
    if (ring == nullptr)
    {
        fprintf(stderr, "[FAIL] shm_ring_create failed: %s\n", strerror(errno));
        return false;
    }

    constexpr uint32_t chunk_size = 512U;
    constexpr uint32_t total_chunks = 24U; // 12'288 entries = 3 full laps
    uint64_t next_push_id = 0U;
    uint64_t next_pop_id = 0U;

    for (uint32_t c = 0U; c < total_chunks; ++c)
    {
        for (uint32_t i = 0U; i < chunk_size; ++i)
        {
            shm_log_entry_t entry = {};
            entry.timestamp_ns = next_push_id;
            entry.pid = 42;
            entry.level = (uint8_t)SHM_LOG_INFO;
            auto n = snprintf(entry.msg, sizeof(entry.msg), "lap-%" PRIu64, next_push_id);
            entry.msg_len = (uint16_t)n;

            if (!shm_ring_try_push(ring, &entry))
            {
                fprintf(stderr, "[FAIL] wraparound push failed at id=%" PRIu64 "\n", next_push_id);
                shm_ring_close(ring, true);
                return false;
            }
            ++next_push_id;
        }

        for (uint32_t i = 0U; i < chunk_size; ++i)
        {
            shm_log_entry_t out = {};
            if (!shm_ring_try_pop(ring, &out) || out.timestamp_ns != next_pop_id)
            {
                fprintf(stderr, "[FAIL] wraparound pop mismatch at id=%" PRIu64 "\n", next_pop_id);
                shm_ring_close(ring, true);
                return false;
            }
            ++next_pop_id;
        }
    }

    shm_ring_close(ring, true);
    if (!verify_shm_unlinked(shm_name))
    {
        return false;
    }

    printf("[PASS] test_ring_wraparound (%" PRIu64 " entries across 3 laps)\n", next_pop_id);
    return true;
}

static void run_producer_child(const char* shm_name, uint32_t worker_id)
{
    auto logger = shm_logger_connect(shm_name);
    if (logger == nullptr)
    {
        _exit(10);
    }

    auto deadline = now_monotonic_sec() + TEST_TIMEOUT_SEC;
    for (uint32_t seq = 0U; seq < MSGS_PER_PRODUCER; ++seq)
    {
        auto level = (shm_log_level_t)(seq % 5U);
        while (!shm_logger_logf(
            logger, level,
            "worker=%" PRIu32 " seq=%" PRIu32 " payload=craft_shm_test_%" PRIu32,
            worker_id, seq, seq))
        {
            if (now_monotonic_sec() > deadline)
            {
                shm_logger_disconnect(logger);
                _exit(11);
            }
            sched_yield();
        }
    }

    shm_logger_disconnect(logger);
    _exit(0);
}

[[nodiscard]] static bool validate_and_record_entry(
    const shm_log_entry_t* entry,
    const pid_t child_pids[PRODUCER_COUNT],
    bool* seen_matrix)
{
    unsigned int worker = 0U;
    unsigned int seq = 0U;
    unsigned int payload_seq = 0U;

    auto matched = sscanf(
        entry->msg,
        "worker=%u seq=%u payload=craft_shm_test_%u",
        &worker, &seq, &payload_seq);
    if (matched != 3 || payload_seq != seq ||
        worker >= PRODUCER_COUNT || seq >= MSGS_PER_PRODUCER)
    {
        fprintf(stderr, "[FAIL] malformed log message: '%s'\n", entry->msg);
        return false;
    }

    char expected[SHM_LOG_MSG_MAX] = {};
    auto expected_len = snprintf(
        expected, sizeof(expected),
        "worker=%u seq=%u payload=craft_shm_test_%u",
        worker, seq, seq);
    if (entry->msg_len != (uint16_t)expected_len || strcmp(entry->msg, expected) != 0)
    {
        fprintf(
            stderr,
            "[FAIL] payload mismatch: expected='%s' got='%s' (len=%u)\n",
            expected, entry->msg, (unsigned int)entry->msg_len);
        return false;
    }

    if (entry->pid != (int32_t)child_pids[worker])
    {
        fprintf(
            stderr,
            "[FAIL] PID mismatch for worker=%u: expected=%d got=%" PRId32 "\n",
            worker, (int)child_pids[worker], entry->pid);
        return false;
    }

    if (entry->timestamp_ns == 0U || entry->level != (uint8_t)(seq % 5U))
    {
        fprintf(
            stderr,
            "[FAIL] invalid metadata for worker=%u seq=%u (ts=%" PRIu64 " level=%u)\n",
            worker, seq, entry->timestamp_ns, (unsigned int)entry->level);
        return false;
    }

    auto idx = (size_t)worker * MSGS_PER_PRODUCER + (size_t)seq;
    if (seen_matrix[idx])
    {
        fprintf(stderr, "[FAIL] duplicate message detected: worker=%u seq=%u\n", worker, seq);
        return false;
    }
    seen_matrix[idx] = true;
    return true;
}

[[nodiscard]] static bool test_multiprocess_mpsc_integrity()
{
    char shm_name[SHM_NAME_MAX_LEN] = {};
    build_unique_shm_name(shm_name, sizeof(shm_name), "mpsc");

    auto ring = shm_ring_create(shm_name);
    if (ring == nullptr)
    {
        fprintf(stderr, "[FAIL] shm_ring_create failed: %s\n", strerror(errno));
        return false;
    }

    auto seen = (bool*)calloc(TOTAL_EXPECTED_MSGS, sizeof(bool));
    if (seen == nullptr)
    {
        shm_ring_close(ring, true);
        return false;
    }

    pid_t child_pids[PRODUCER_COUNT] = {};
    fflush(stdout);
    fflush(stderr);

    for (uint32_t w = 0U; w < PRODUCER_COUNT; ++w)
    {
        auto pid = fork();
        if (pid < 0)
        {
            perror("fork");
            free(seen);
            shm_ring_close(ring, true);
            return false;
        }
        if (pid == 0)
        {
            run_producer_child(shm_name, w);
        }
        child_pids[w] = pid;
    }

    uint32_t reaped_children = 0U;
    uint32_t received_count = 0U;
    bool ok = true;
    auto deadline = now_monotonic_sec() + TEST_TIMEOUT_SEC;

    while (reaped_children < PRODUCER_COUNT)
    {
        shm_log_entry_t entry = {};
        uint32_t popped = 0U;
        while (shm_ring_try_pop(ring, &entry))
        {
            if (!validate_and_record_entry(&entry, child_pids, seen))
            {
                ok = false;
            }
            ++received_count;
            ++popped;
        }

        for (;;)
        {
            int status = 0;
            auto done_pid = waitpid(-1, &status, WNOHANG);
            if (done_pid <= 0)
            {
                break;
            }
            ++reaped_children;
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            {
                fprintf(
                    stderr,
                    "[FAIL] producer pid=%d exited abnormally (status=%d)\n",
                    (int)done_pid, status);
                ok = false;
            }
        }

        if (now_monotonic_sec() > deadline)
        {
            fprintf(stderr, "[FAIL] multiprocess test timed out\n");
            ok = false;
            break;
        }

        if (popped == 0U && reaped_children < PRODUCER_COUNT)
        {
            sched_yield();
        }
    }

    // Drain any remaining entries published just before children exited.
    shm_log_entry_t tail_entry = {};
    while (shm_ring_try_pop(ring, &tail_entry))
    {
        if (!validate_and_record_entry(&tail_entry, child_pids, seen))
        {
            ok = false;
        }
        ++received_count;
    }

    // Ensure no zombie children remain if we exited loop early on timeout.
    while (reaped_children < PRODUCER_COUNT)
    {
        int status = 0;
        if (waitpid(-1, &status, 0) > 0)
        {
            ++reaped_children;
        }
        else
        {
            break;
        }
    }

    if (received_count != TOTAL_EXPECTED_MSGS)
    {
        fprintf(
            stderr,
            "[FAIL] expected %" PRIu32 " messages, received %" PRIu32 "\n",
            TOTAL_EXPECTED_MSGS, received_count);
        ok = false;
    }

    for (uint32_t w = 0U; w < PRODUCER_COUNT && ok; ++w)
    {
        for (uint32_t s = 0U; s < MSGS_PER_PRODUCER; ++s)
        {
            if (!seen[(size_t)w * MSGS_PER_PRODUCER + (size_t)s])
            {
                fprintf(stderr, "[FAIL] missing message worker=%" PRIu32 " seq=%" PRIu32 "\n", w, s);
                ok = false;
                break;
            }
        }
    }

    auto backpressure_retries = shm_ring_dropped(ring);
    free(seen);
    shm_ring_close(ring, true);

    if (!verify_shm_unlinked(shm_name))
    {
        return false;
    }

    if (!ok)
    {
        return false;
    }

    printf(
        "[PASS] test_multiprocess_mpsc_integrity (%" PRIu32 " producers x %" PRIu32 " msgs = %" PRIu32
        ", full-ring retries=%" PRIu64 ")\n",
        PRODUCER_COUNT, MSGS_PER_PRODUCER, received_count, backpressure_retries);
    return true;
}

int main()
{
    if (!test_single_process_fifo_and_backpressure())
    {
        return 1;
    }
    if (!test_ring_wraparound())
    {
        return 1;
    }
    if (!test_multiprocess_mpsc_integrity())
    {
        return 1;
    }
    printf("All lab06_shm_logger tests passed!\n");
    return 0;
}

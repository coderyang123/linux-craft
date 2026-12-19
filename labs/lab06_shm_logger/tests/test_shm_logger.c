#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "shm_logger.h"
#include "shm_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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
    bool reaped[PRODUCER_COUNT] = {};
    fflush(stdout);
    fflush(stderr);

    for (uint32_t w = 0U; w < PRODUCER_COUNT; ++w)
    {
        auto pid = fork();
        if (pid < 0)
        {
            perror("fork");
            for (uint32_t j = 0U; j < w; ++j)
            {
                (void)kill(child_pids[j], SIGTERM);
            }
            for (uint32_t j = 0U; j < w; ++j)
            {
                int status = 0;
                while (waitpid(child_pids[j], &status, 0) < 0 && errno == EINTR)
                {
                }
            }
            free(seen);
            shm_ring_close(ring, true);
            return false;
        }
        if (pid == 0)
        {
            /* Never unlink the parent's shared-memory segment from the child. */
            ring->is_owner = false;
            shm_ring_close(ring, false);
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

        for (uint32_t w = 0U; w < PRODUCER_COUNT; ++w)
        {
            if (reaped[w])
            {
                continue;
            }
            int status = 0;
            auto done_pid = waitpid(child_pids[w], &status, WNOHANG);
            if (done_pid == child_pids[w])
            {
                reaped[w] = true;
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
            else if (done_pid < 0 && errno != EINTR)
            {
                fprintf(
                    stderr,
                    "[FAIL] waitpid(%d) failed: %s\n",
                    (int)child_pids[w], strerror(errno));
                reaped[w] = true;
                ++reaped_children;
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
    for (uint32_t w = 0U; w < PRODUCER_COUNT; ++w)
    {
        if (reaped[w])
        {
            continue;
        }
        (void)kill(child_pids[w], SIGTERM);
        int status = 0;
        while (waitpid(child_pids[w], &status, 0) < 0 && errno == EINTR)
        {
        }
        reaped[w] = true;
        ++reaped_children;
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

[[nodiscard]] static bool test_invalid_names_and_errors()
{
    char overlong[SHM_NAME_MAX_LEN + 8U];
    overlong[0] = '/';
    memset(overlong + 1, 'a', sizeof(overlong) - 2U);
    overlong[sizeof(overlong) - 1U] = '\0';

    const char* bad_names[] = {
        nullptr,
        "",
        "no_slash",
        "/",
        "/.",
        "/..",
        "/nested/name",
        overlong,
    };

    for (size_t i = 0U; i < sizeof(bad_names) / sizeof(bad_names[0]); ++i)
    {
        errno = 0;
        if (shm_ring_create(bad_names[i]) != nullptr || errno != EINVAL)
        {
            fprintf(stderr, "[FAIL] shm_ring_create accepted bad name idx=%zu (errno=%d)\n", i, errno);
            return false;
        }
        errno = 0;
        if (shm_ring_open(bad_names[i]) != nullptr || errno != EINVAL)
        {
            fprintf(stderr, "[FAIL] shm_ring_open accepted bad name idx=%zu (errno=%d)\n", i, errno);
            return false;
        }
    }

    // EEXIST on duplicate create.
    char shm_name[SHM_NAME_MAX_LEN] = {};
    build_unique_shm_name(shm_name, sizeof(shm_name), "eexist");
    auto ring = shm_ring_create(shm_name);
    if (ring == nullptr)
    {
        fprintf(stderr, "[FAIL] shm_ring_create failed: %s\n", strerror(errno));
        return false;
    }

    errno = 0;
    auto dup = shm_ring_create(shm_name);
    if (dup != nullptr || errno != EEXIST)
    {
        if (dup != nullptr)
        {
            shm_ring_close(dup, false);
        }
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] expected EEXIST on duplicate create, got errno=%d\n", errno);
        return false;
    }

    // Corrupt header fields must yield EPROTO.
    ring->header->header_size += 64U;
    errno = 0;
    auto bad_hdr = shm_ring_open(shm_name);
    if (bad_hdr != nullptr || errno != EPROTO)
    {
        if (bad_hdr != nullptr)
        {
            shm_ring_close(bad_hdr, false);
        }
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] expected EPROTO on bad header_size, got errno=%d\n", errno);
        return false;
    }
    ring->header->header_size = (uint32_t)sizeof(shm_ring_header_t);

    ring->header->msg_max = (uint32_t)(SHM_LOG_MSG_MAX + 1U);
    errno = 0;
    bad_hdr = shm_ring_open(shm_name);
    if (bad_hdr != nullptr || errno != EPROTO)
    {
        if (bad_hdr != nullptr)
        {
            shm_ring_close(bad_hdr, false);
        }
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] expected EPROTO on bad msg_max, got errno=%d\n", errno);
        return false;
    }
    ring->header->msg_max = (uint32_t)SHM_LOG_MSG_MAX;

    ring->header->magic ^= 0x1U;
    errno = 0;
    bad_hdr = shm_ring_open(shm_name);
    if (bad_hdr != nullptr || errno != EPROTO)
    {
        if (bad_hdr != nullptr)
        {
            shm_ring_close(bad_hdr, false);
        }
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] expected EPROTO on bad magic, got errno=%d\n", errno);
        return false;
    }

    shm_ring_close(ring, true);

    // Truncated segment must fail with EINVAL.
    char trunc_name[SHM_NAME_MAX_LEN] = {};
    build_unique_shm_name(trunc_name, sizeof(trunc_name), "trunc");
    (void)shm_unlink(trunc_name);
    auto fd = shm_open(trunc_name, O_CREAT | O_EXCL | O_RDWR, 0660);
    if (fd < 0)
    {
        fprintf(stderr, "[FAIL] shm_open for trunc test failed: %s\n", strerror(errno));
        return false;
    }
    if (ftruncate(fd, (off_t)(sizeof(shm_ring_header_t) / 2U)) < 0)
    {
        close(fd);
        (void)shm_unlink(trunc_name);
        fprintf(stderr, "[FAIL] ftruncate for trunc test failed: %s\n", strerror(errno));
        return false;
    }
    close(fd);

    errno = 0;
    auto trunc_ring = shm_ring_open(trunc_name);
    auto trunc_errno = errno;
    (void)shm_unlink(trunc_name);
    if (trunc_ring != nullptr || trunc_errno != EINVAL)
    {
        if (trunc_ring != nullptr)
        {
            shm_ring_close(trunc_ring, false);
        }
        fprintf(stderr, "[FAIL] expected EINVAL on truncated segment, got errno=%d\n", trunc_errno);
        return false;
    }

    printf("[PASS] test_invalid_names_and_errors\n");
    return true;
}

[[nodiscard]] static bool test_truncation_and_control_bytes()
{
    char shm_name[SHM_NAME_MAX_LEN] = {};
    build_unique_shm_name(shm_name, sizeof(shm_name), "truncmsg");

    auto ring = shm_ring_create(shm_name);
    if (ring == nullptr)
    {
        fprintf(stderr, "[FAIL] shm_ring_create failed: %s\n", strerror(errno));
        return false;
    }

    auto logger = shm_logger_connect(shm_name);
    if (logger == nullptr)
    {
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] shm_logger_connect failed: %s\n", strerror(errno));
        return false;
    }

    if (shm_logger_write(logger, SHM_LOG_INFO, nullptr, 1U))
    {
        shm_logger_disconnect(logger);
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] expected failure on nullptr msg with len=1\n");
        return false;
    }
    if (!shm_logger_write(logger, SHM_LOG_INFO, nullptr, 0U))
    {
        shm_logger_disconnect(logger);
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] expected success on nullptr msg with len=0\n");
        return false;
    }

    char big[SHM_LOG_MSG_MAX + 64U];
    memset(big, 'X', sizeof(big));
    if (!shm_logger_write(logger, SHM_LOG_WARN, big, sizeof(big)))
    {
        shm_logger_disconnect(logger);
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] shm_logger_write(big) failed\n");
        return false;
    }

    if (!shm_logger_logf(logger, SHM_LOG_ERROR, "%.*s", (int)sizeof(big), big))
    {
        shm_logger_disconnect(logger);
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] shm_logger_logf(big) failed\n");
        return false;
    }

    static const char raw_ctrl[] = "hello\r\nworld\0after\x01end";
    constexpr size_t raw_ctrl_len = sizeof(raw_ctrl) - 1U;
    if (!shm_logger_write(logger, SHM_LOG_INFO, raw_ctrl, raw_ctrl_len))
    {
        shm_logger_disconnect(logger);
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] shm_logger_write(raw_ctrl) failed\n");
        return false;
    }

    shm_log_entry_t out = {};
    if (!shm_ring_try_pop(ring, &out) || out.msg_len != 0U || out.msg[0] != '\0')
    {
        shm_logger_disconnect(logger);
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] empty message check failed\n");
        return false;
    }

    for (int i = 0; i < 2; ++i)
    {
        if (!shm_ring_try_pop(ring, &out) ||
            out.msg_len != (uint16_t)(SHM_LOG_MSG_MAX - 1U) ||
            out.msg[SHM_LOG_MSG_MAX - 1U] != '\0' ||
            memcmp(out.msg, big, SHM_LOG_MSG_MAX - 1U) != 0)
        {
            shm_logger_disconnect(logger);
            shm_ring_close(ring, true);
            fprintf(stderr, "[FAIL] truncation check %d failed (len=%u)\n", i, (unsigned)out.msg_len);
            return false;
        }
    }

    if (!shm_ring_try_pop(ring, &out) ||
        out.msg_len != (uint16_t)raw_ctrl_len ||
        out.msg[raw_ctrl_len] != '\0' ||
        memcmp(out.msg, raw_ctrl, raw_ctrl_len) != 0)
    {
        shm_logger_disconnect(logger);
        shm_ring_close(ring, true);
        fprintf(stderr, "[FAIL] embedded NUL / CRLF preservation check failed\n");
        return false;
    }

    shm_logger_disconnect(logger);
    shm_ring_close(ring, true);
    if (!verify_shm_unlinked(shm_name))
    {
        return false;
    }

    printf("[PASS] test_truncation_and_control_bytes\n");
    return true;
}

typedef struct cold_start_ctx
{
    const char* shm_name;
    pthread_barrier_t barrier;
    shm_ring_t* created;
    _Atomic size_t open_ok;
} cold_start_ctx_t;

static void* cold_start_creator_fn(void* arg)
{
    auto ctx = (cold_start_ctx_t*)arg;
    pthread_barrier_wait(&ctx->barrier);
    ctx->created = shm_ring_create(ctx->shm_name);
    return nullptr;
}

static void* cold_start_opener_fn(void* arg)
{
    auto ctx = (cold_start_ctx_t*)arg;
    pthread_barrier_wait(&ctx->barrier);

    auto deadline = now_monotonic_sec() + TEST_TIMEOUT_SEC;
    shm_ring_t* r = nullptr;
    while (r == nullptr)
    {
        errno = 0;
        r = shm_ring_open(ctx->shm_name);
        if (r != nullptr)
        {
            break;
        }
        if (errno != ENOENT)
        {
            return nullptr;
        }
        if (now_monotonic_sec() > deadline)
        {
            return nullptr;
        }
        sched_yield();
    }

    shm_log_entry_t entry = {};
    entry.timestamp_ns = 1234ULL;
    entry.pid = (int32_t)getpid();
    entry.level = (uint8_t)SHM_LOG_INFO;
    memcpy(entry.msg, "cold", 5U);
    entry.msg_len = 4U;

    bool pushed = shm_ring_try_push(r, &entry);
    shm_ring_close(r, false);
    if (pushed)
    {
        atomic_fetch_add_explicit(&ctx->open_ok, 1U, memory_order_release);
    }
    return nullptr;
}

[[nodiscard]] static bool test_concurrent_cold_start()
{
    constexpr size_t OPENERS = 4U;
    constexpr size_t ITERATIONS = 5U;

    for (size_t iter = 0U; iter < ITERATIONS; ++iter)
    {
        char shm_name[SHM_NAME_MAX_LEN] = {};
        snprintf(shm_name, sizeof(shm_name), "/craft_shm_cold_%d_%zu", (int)getpid(), iter);
        (void)shm_unlink(shm_name);

        cold_start_ctx_t ctx = {};
        ctx.shm_name = shm_name;
        ctx.created = nullptr;
        atomic_init(&ctx.open_ok, 0U);
        if (pthread_barrier_init(&ctx.barrier, nullptr, (unsigned int)(OPENERS + 1U)) != 0)
        {
            fprintf(stderr, "[FAIL] pthread_barrier_init failed\n");
            return false;
        }

        pthread_t creator;
        pthread_t openers[OPENERS];
        if (pthread_create(&creator, nullptr, cold_start_creator_fn, &ctx) != 0)
        {
            pthread_barrier_destroy(&ctx.barrier);
            return false;
        }
        for (size_t i = 0U; i < OPENERS; ++i)
        {
            if (pthread_create(&openers[i], nullptr, cold_start_opener_fn, &ctx) != 0)
            {
                pthread_join(creator, nullptr);
                for (size_t j = 0U; j < i; ++j)
                {
                    pthread_join(openers[j], nullptr);
                }
                if (ctx.created != nullptr)
                {
                    shm_ring_close(ctx.created, true);
                }
                pthread_barrier_destroy(&ctx.barrier);
                return false;
            }
        }

        pthread_join(creator, nullptr);
        for (size_t i = 0U; i < OPENERS; ++i)
        {
            pthread_join(openers[i], nullptr);
        }
        pthread_barrier_destroy(&ctx.barrier);

        bool ok = (ctx.created != nullptr) &&
            (atomic_load_explicit(&ctx.open_ok, memory_order_acquire) == OPENERS);
        size_t popped = 0U;
        if (ctx.created != nullptr)
        {
            shm_log_entry_t entry = {};
            while (shm_ring_try_pop(ctx.created, &entry))
            {
                if (entry.msg_len != 4U || strcmp(entry.msg, "cold") != 0)
                {
                    ok = false;
                }
                ++popped;
            }
            shm_ring_close(ctx.created, true);
        }
        if (!ok || popped != OPENERS || !verify_shm_unlinked(shm_name))
        {
            fprintf(stderr, "[FAIL] concurrent cold start failed at iter=%zu (popped=%zu)\n", iter, popped);
            return false;
        }
    }

    printf("[PASS] test_concurrent_cold_start (%zu iterations x %zu openers)\n", ITERATIONS, OPENERS);
    return true;
}

typedef struct mt_producer_ctx
{
    const char* shm_name;
    uint32_t thread_id;
    bool ok;
} mt_producer_ctx_t;

static constexpr uint32_t MT_MSGS_PER_THREAD = 1'000U;

static void* mt_producer_fn(void* arg)
{
    auto ctx = (mt_producer_ctx_t*)arg;
    auto logger = shm_logger_connect(ctx->shm_name);
    if (logger == nullptr)
    {
        ctx->ok = false;
        return nullptr;
    }

    auto deadline = now_monotonic_sec() + TEST_TIMEOUT_SEC;
    for (uint32_t seq = 0U; seq < MT_MSGS_PER_THREAD; ++seq)
    {
        while (!shm_logger_logf(logger, SHM_LOG_INFO, "tid=%" PRIu32 " seq=%" PRIu32, ctx->thread_id, seq))
        {
            if (now_monotonic_sec() > deadline)
            {
                shm_logger_disconnect(logger);
                ctx->ok = false;
                return nullptr;
            }
            sched_yield();
        }
    }

    shm_logger_disconnect(logger);
    ctx->ok = true;
    return nullptr;
}

[[nodiscard]] static bool test_multithreaded_mpsc_tsan()
{
    constexpr uint32_t THREADS = 4U;
    constexpr uint32_t TOTAL = THREADS * MT_MSGS_PER_THREAD;

    char shm_name[SHM_NAME_MAX_LEN] = {};
    build_unique_shm_name(shm_name, sizeof(shm_name), "mt");

    auto ring = shm_ring_create(shm_name);
    if (ring == nullptr)
    {
        fprintf(stderr, "[FAIL] shm_ring_create failed: %s\n", strerror(errno));
        return false;
    }

    auto seen = (bool*)calloc(TOTAL, sizeof(bool));
    if (seen == nullptr)
    {
        shm_ring_close(ring, true);
        return false;
    }

    mt_producer_ctx_t ctxs[THREADS] = {};
    pthread_t threads[THREADS] = {};
    for (uint32_t t = 0U; t < THREADS; ++t)
    {
        ctxs[t].shm_name = shm_name;
        ctxs[t].thread_id = t;
        if (pthread_create(&threads[t], nullptr, mt_producer_fn, &ctxs[t]) != 0)
        {
            for (uint32_t j = 0U; j < t; ++j)
            {
                pthread_join(threads[j], nullptr);
            }
            free(seen);
            shm_ring_close(ring, true);
            return false;
        }
    }

    uint32_t received = 0U;
    bool ok = true;
    auto deadline = now_monotonic_sec() + TEST_TIMEOUT_SEC;
    while (received < TOTAL)
    {
        shm_log_entry_t entry = {};
        if (shm_ring_try_pop(ring, &entry))
        {
            unsigned int tid = 0U;
            unsigned int seq = 0U;
            if (sscanf(entry.msg, "tid=%u seq=%u", &tid, &seq) != 2 ||
                tid >= THREADS || seq >= MT_MSGS_PER_THREAD)
            {
                fprintf(stderr, "[FAIL] malformed mt message: '%s'\n", entry.msg);
                ok = false;
                break;
            }
            auto idx = (size_t)tid * MT_MSGS_PER_THREAD + (size_t)seq;
            if (seen[idx])
            {
                fprintf(stderr, "[FAIL] duplicate mt message tid=%u seq=%u\n", tid, seq);
                ok = false;
                break;
            }
            seen[idx] = true;
            ++received;
        }
        else
        {
            if (now_monotonic_sec() > deadline)
            {
                fprintf(stderr, "[FAIL] mt test timed out (received=%" PRIu32 ")\n", received);
                ok = false;
                break;
            }
            sched_yield();
        }
    }

    for (uint32_t t = 0U; t < THREADS; ++t)
    {
        pthread_join(threads[t], nullptr);
        if (!ctxs[t].ok)
        {
            ok = false;
        }
    }

    free(seen);
    shm_ring_close(ring, true);
    if (!verify_shm_unlinked(shm_name) || !ok || received != TOTAL)
    {
        return false;
    }

    printf("[PASS] test_multithreaded_mpsc_tsan (%" PRIu32 " threads x %" PRIu32 " msgs)\n",
           THREADS, MT_MSGS_PER_THREAD);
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
    // Run fork-based test before creating any threads (keeps TSan fork-safe).
    if (!test_multiprocess_mpsc_integrity())
    {
        return 1;
    }
    if (!test_invalid_names_and_errors())
    {
        return 1;
    }
    if (!test_truncation_and_control_bytes())
    {
        return 1;
    }
    if (!test_concurrent_cold_start())
    {
        return 1;
    }
    if (!test_multithreaded_mpsc_tsan())
    {
        return 1;
    }
    printf("All lab06_shm_logger tests passed!\n");
    return 0;
}
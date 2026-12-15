#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "shm_logger.h"
#include "shm_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static constexpr size_t STAGE_BUF_CAPACITY = 65'536U;
static constexpr size_t MAX_FORMATTED_LINE = 512U;
static constexpr uint32_t DRAIN_BATCH_LIMIT = 256U;
static constexpr uint64_t DEFAULT_ROTATE_BYTES = 10'485'760ULL; // 10 MiB
static constexpr uint64_t DEFAULT_FSYNC_INTERVAL_MS = 1'000ULL;
static constexpr long IDLE_SLEEP_NS = 1'000'000L; // 1 ms
static constexpr uint64_t NS_PER_SEC = 1'000'000'000ULL;
static constexpr uint64_t NS_PER_MS = 1'000'000ULL;
static constexpr mode_t LOG_FILE_MODE = 0644U;
static constexpr size_t ROTATE_PATH_MAX = 1'024U;

static const char DEFAULT_SHM_NAME[] = "/craft_shm_logger";
static const char DEFAULT_LOG_PATH[] = "/tmp/craft_shm.log";

static volatile sig_atomic_t g_stop_requested = 0;

static void handle_stop_signal(int)
{
    g_stop_requested = 1;
}

[[nodiscard]] static bool install_signal_handlers()
{
    struct sigaction sa = {};
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, nullptr) != 0)
    {
        return false;
    }
    if (sigaction(SIGTERM, &sa, nullptr) != 0)
    {
        return false;
    }
    return true;
}

[[nodiscard]] static uint64_t current_monotonic_ms()
{
    struct timespec ts = {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    {
        return 0U;
    }
    return (uint64_t)ts.tv_sec * 1'000ULL + (uint64_t)ts.tv_nsec / NS_PER_MS;
}

[[nodiscard]] static bool write_all(int fd, const uint8_t* buf, size_t len)
{
    size_t total_written = 0U;
    while (total_written < len)
    {
        auto n = write(fd, buf + total_written, len - total_written);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            errno = EIO;
            return false;
        }
        total_written += (size_t)n;
    }
    return true;
}

typedef struct
{
    int fd;
    const char* log_path;
    uint64_t current_file_bytes;
    uint64_t max_rotate_bytes;
    uint64_t fsync_interval_ms;
    uint64_t last_fsync_ms;
    bool dirty;
    size_t stage_used;
    uint8_t stage_buf[STAGE_BUF_CAPACITY];
} daemon_writer_t;

[[nodiscard]] static bool writer_open_file(daemon_writer_t* writer)
{
    auto fd = open(
        writer->log_path,
        O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
        LOG_FILE_MODE);
    if (fd < 0)
    {
        return false;
    }

    struct stat st = {};
    if (fstat(fd, &st) == 0 && st.st_size > 0)
    {
        writer->current_file_bytes = (uint64_t)st.st_size;
    }
    else
    {
        writer->current_file_bytes = 0U;
    }

    writer->fd = fd;
    writer->dirty = false;
    writer->last_fsync_ms = current_monotonic_ms();
    return true;
}

[[nodiscard]] static bool writer_rotate(daemon_writer_t* writer)
{
    if (writer->fd >= 0)
    {
        if (writer->dirty)
        {
            (void)fsync(writer->fd);
        }
        close(writer->fd);
        writer->fd = -1;
    }

    char backup_path[ROTATE_PATH_MAX] = {};
    auto n = snprintf(backup_path, sizeof(backup_path), "%s.1", writer->log_path);
    if (n > 0 && (size_t)n < sizeof(backup_path))
    {
        (void)rename(writer->log_path, backup_path);
    }

    return writer_open_file(writer);
}

[[nodiscard]] static bool writer_flush(daemon_writer_t* writer)
{
    if (writer->stage_used == 0U)
    {
        return true;
    }

    if (!write_all(writer->fd, writer->stage_buf, writer->stage_used))
    {
        return false;
    }

    writer->current_file_bytes += (uint64_t)writer->stage_used;
    writer->stage_used = 0U;
    writer->dirty = true;

    if (writer->max_rotate_bytes > 0U &&
        writer->current_file_bytes >= writer->max_rotate_bytes)
    {
        return writer_rotate(writer);
    }
    return true;
}

static void writer_maybe_fsync(daemon_writer_t* writer, bool force)
{
    if (!writer->dirty || writer->fd < 0)
    {
        return;
    }

    auto now_ms = current_monotonic_ms();
    if (force || (now_ms - writer->last_fsync_ms) >= writer->fsync_interval_ms)
    {
        if (fsync(writer->fd) == 0)
        {
            writer->dirty = false;
            writer->last_fsync_ms = now_ms;
        }
    }
}

[[nodiscard]] static bool writer_append_entry(
    daemon_writer_t* writer,
    const shm_log_entry_t* entry)
{
    if ((STAGE_BUF_CAPACITY - writer->stage_used) < MAX_FORMATTED_LINE)
    {
        if (!writer_flush(writer))
        {
            return false;
        }
    }

    size_t clean_len = entry->msg_len;
    if (clean_len >= SHM_LOG_MSG_MAX)
    {
        clean_len = SHM_LOG_MSG_MAX - 1U;
    }
    while (clean_len > 0U &&
        (entry->msg[clean_len - 1U] == '\n' || entry->msg[clean_len - 1U] == '\r'))
    {
        --clean_len;
    }

    auto sec = (time_t)(entry->timestamp_ns / NS_PER_SEC);
    auto nsec = (uint32_t)(entry->timestamp_ns % NS_PER_SEC);
    struct tm tm_val = {};
    auto dest = (char*)(writer->stage_buf + writer->stage_used);
    auto avail = STAGE_BUF_CAPACITY - writer->stage_used;
    auto level_str = shm_logger_level_name((shm_log_level_t)entry->level);

    int written = 0;
    if (localtime_r(&sec, &tm_val) != nullptr)
    {
        written = snprintf(
            dest, avail,
            "%04d-%02d-%02d %02d:%02d:%02d.%09" PRIu32 " [%-5s] [pid=%" PRId32 "] %.*s\n",
            tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
            tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec, nsec,
            level_str, entry->pid, (int)clean_len, entry->msg);
    }
    else
    {
        written = snprintf(
            dest, avail,
            "%" PRIu64 " [%-5s] [pid=%" PRId32 "] %.*s\n",
            entry->timestamp_ns, level_str, entry->pid, (int)clean_len, entry->msg);
    }

    if (written > 0)
    {
        auto used = ((size_t)written < avail) ? (size_t)written : (avail - 1U);
        writer->stage_used += used;
    }
    return true;
}

[[nodiscard]] static bool parse_u64(const char* str, uint64_t* out_val)
{
    if (str == nullptr || str[0] == '\0' || str[0] == '-')
    {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    auto val = strtoull(str, &end, 10);
    if (errno != 0 || end == str || *end != '\0')
    {
        return false;
    }
    *out_val = (uint64_t)val;
    return true;
}

static void print_usage(const char* prog)
{
    fprintf(
        stderr,
        "Usage: %s [options]\n"
        "Options:\n"
        "  -s <shm_name>    POSIX shared memory name (default: %s)\n"
        "  -o <log_path>    Target log file path (default: %s)\n"
        "  -r <bytes>       Max log file size before rotation (default: %" PRIu64 ")\n"
        "  -f <ms>          Periodic fsync interval in ms (default: %" PRIu64 ")\n"
        "  --force          Remove stale shared memory segment before creating\n"
        "  -h, --help       Show this help message\n",
        prog, DEFAULT_SHM_NAME, DEFAULT_LOG_PATH,
        DEFAULT_ROTATE_BYTES, DEFAULT_FSYNC_INTERVAL_MS);
}

int main(int argc, char* argv[])
{
    const char* shm_name = DEFAULT_SHM_NAME;
    const char* log_path = DEFAULT_LOG_PATH;
    auto max_rotate_bytes = DEFAULT_ROTATE_BYTES;
    auto fsync_interval_ms = DEFAULT_FSYNC_INTERVAL_MS;
    bool force_cleanup = false;

    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "-s") == 0 && (i + 1) < argc)
        {
            shm_name = argv[++i];
        }
        else if (strcmp(argv[i], "-o") == 0 && (i + 1) < argc)
        {
            log_path = argv[++i];
        }
        else if (strcmp(argv[i], "-r") == 0 && (i + 1) < argc)
        {
            if (!parse_u64(argv[++i], &max_rotate_bytes))
            {
                fprintf(stderr, "Invalid rotation size: %s\n", argv[i]);
                return 2;
            }
        }
        else if (strcmp(argv[i], "-f") == 0 && (i + 1) < argc)
        {
            if (!parse_u64(argv[++i], &fsync_interval_ms))
            {
                fprintf(stderr, "Invalid fsync interval: %s\n", argv[i]);
                return 2;
            }
        }
        else if (strcmp(argv[i], "--force") == 0)
        {
            force_cleanup = true;
        }
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
        {
            print_usage(argv[0]);
            return 0;
        }
        else
        {
            fprintf(stderr, "Unknown or incomplete option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (!install_signal_handlers())
    {
        perror("sigaction");
        return 1;
    }

    if (force_cleanup)
    {
        (void)shm_unlink(shm_name);
    }

    auto ring = shm_ring_create(shm_name);
    if (ring == nullptr)
    {
        fprintf(
            stderr,
            "Failed to create shared memory ring '%s': %s\n",
            shm_name, strerror(errno));
        if (errno == EEXIST)
        {
            fprintf(
                stderr,
                "Hint: another daemon may be running, or a stale segment exists in /dev/shm%s.\n"
                "      Inspect /dev/shm or rerun with --force after confirming no live daemon.\n",
                shm_name);
        }
        return 1;
    }

    auto writer = (daemon_writer_t*)calloc(1U, sizeof(daemon_writer_t));
    if (writer == nullptr)
    {
        perror("calloc");
        shm_ring_close(ring, true);
        return 1;
    }

    writer->fd = -1;
    writer->log_path = log_path;
    writer->max_rotate_bytes = max_rotate_bytes;
    writer->fsync_interval_ms = fsync_interval_ms;

    if (!writer_open_file(writer))
    {
        fprintf(
            stderr,
            "Failed to open log file '%s': %s\n",
            log_path, strerror(errno));
        free(writer);
        shm_ring_close(ring, true);
        return 1;
    }

    fprintf(
        stderr,
        "[shm_logger_daemon] started: pid=%d shm=%s log=%s rotate=%" PRIu64 "B fsync=%" PRIu64 "ms\n",
        (int)getpid(), shm_name, log_path, max_rotate_bytes, fsync_interval_ms);

    uint64_t total_consumed = 0U;
    shm_log_entry_t entry = {};
    int exit_code = 0;

    while (g_stop_requested == 0)
    {
        uint32_t batch_count = 0U;
        while (batch_count < DRAIN_BATCH_LIMIT && shm_ring_try_pop(ring, &entry))
        {
            if (!writer_append_entry(writer, &entry))
            {
                perror("write");
                exit_code = 1;
                g_stop_requested = 1;
                break;
            }
            ++batch_count;
            ++total_consumed;
        }

        if (batch_count == 0U)
        {
            if (!writer_flush(writer))
            {
                perror("write");
                exit_code = 1;
                break;
            }
            writer_maybe_fsync(writer, false);

            struct timespec idle_ts = {
                .tv_sec = 0,
                .tv_nsec = IDLE_SLEEP_NS,
            };
            nanosleep(&idle_ts, nullptr);
        }
        else if ((current_monotonic_ms() - writer->last_fsync_ms) >= writer->fsync_interval_ms)
        {
            if (!writer_flush(writer))
            {
                perror("write");
                exit_code = 1;
                break;
            }
            writer_maybe_fsync(writer, true);
        }
    }

    // Graceful shutdown: drain any remaining entries left in the ring buffer.
    while (exit_code == 0 && shm_ring_try_pop(ring, &entry))
    {
        if (!writer_append_entry(writer, &entry))
        {
            perror("write");
            exit_code = 1;
            break;
        }
        ++total_consumed;
    }

    if (exit_code == 0 && !writer_flush(writer))
    {
        perror("write");
        exit_code = 1;
    }
    writer_maybe_fsync(writer, true);

    auto total_dropped = shm_ring_dropped(ring);
    if (writer->fd >= 0)
    {
        close(writer->fd);
        writer->fd = -1;
    }
    free(writer);
    shm_ring_close(ring, true);

    fprintf(
        stderr,
        "[shm_logger_daemon] stopped cleanly: consumed=%" PRIu64 " dropped=%" PRIu64 "\n",
        total_consumed, total_dropped);

    return exit_code;
}

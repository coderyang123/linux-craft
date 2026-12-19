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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SHM_LOGGER_DAEMON_PATH
#error "SHM_LOGGER_DAEMON_PATH must be defined by CMake"
#endif

static constexpr uint64_t WAIT_TIMEOUT_SEC = 10ULL;
static constexpr long POLL_SLEEP_NS = 10'000'000L; // 10 ms
static constexpr uint32_t NORMAL_MSG_COUNT = 40U;
static constexpr uint32_t SENTINEL_MSG_COUNT = 10U;

[[nodiscard]] static uint64_t now_monotonic_sec()
{
    struct timespec ts = {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0)
    {
        return 0U;
    }
    return (uint64_t)ts.tv_sec;
}

static void sleep_poll()
{
    struct timespec ts = {.tv_sec = 0, .tv_nsec = POLL_SLEEP_NS};
    nanosleep(&ts, nullptr);
}

[[nodiscard]] static bool read_file_all(const char* path, char** out_buf, size_t* out_len)
{
    auto fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        return false;
    }

    struct stat st = {};
    if (fstat(fd, &st) < 0 || st.st_size < 0)
    {
        close(fd);
        return false;
    }

    auto size = (size_t)st.st_size;
    auto buf = (char*)malloc(size + 1U);
    if (buf == nullptr)
    {
        close(fd);
        return false;
    }

    size_t got = 0U;
    while (got < size)
    {
        auto n = read(fd, buf + got, size - got);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            free(buf);
            close(fd);
            return false;
        }
        if (n == 0)
        {
            break;
        }
        got += (size_t)n;
    }
    close(fd);

    buf[got] = '\0';
    *out_buf = buf;
    *out_len = got;
    return true;
}

[[nodiscard]] static bool run_daemon_expect_fail(char* const argv[])
{
    auto pid = fork();
    if (pid < 0)
    {
        perror("fork");
        return false;
    }
    if (pid == 0)
    {
        auto devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0)
        {
            (void)dup2(devnull, STDERR_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            close(devnull);
        }
        execv(SHM_LOGGER_DAEMON_PATH, argv);
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
    {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) != 0;
}

[[nodiscard]] static bool wait_daemon_exit_zero(pid_t pid)
{
    auto deadline = now_monotonic_sec() + WAIT_TIMEOUT_SEC;
    for (;;)
    {
        int status = 0;
        auto res = waitpid(pid, &status, WNOHANG);
        if (res == pid)
        {
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            {
                fprintf(stderr, "[FAIL] daemon exited abnormally (status=%d)\n", status);
                return false;
            }
            return true;
        }
        if (res < 0 && errno != EINTR)
        {
            fprintf(stderr, "[FAIL] waitpid failed: %s\n", strerror(errno));
            return false;
        }
        if (now_monotonic_sec() > deadline)
        {
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            {
            }
            fprintf(stderr, "[FAIL] daemon did not exit within timeout\n");
            return false;
        }
        sleep_poll();
    }
}

[[nodiscard]] static bool contains_forbidden_control_bytes(const char* buf, size_t len)
{
    for (size_t i = 0U; i < len; ++i)
    {
        auto ch = (unsigned char)buf[i];
        if (ch == '\n')
        {
            continue;
        }
        if (ch < 0x20U || ch == 0x7FU)
        {
            fprintf(stderr, "[FAIL] unexpected control byte 0x%02x at offset %zu\n", ch, i);
            return true;
        }
    }
    return false;
}

[[nodiscard]] static bool test_cli_validation(const char* log_path, const char* shm_name)
{
    char* argv_bad_force[] = {
        SHM_LOGGER_DAEMON_PATH, "--force", "-s", "/..", "-o", (char*)log_path, nullptr
    };
    if (!run_daemon_expect_fail(argv_bad_force))
    {
        fprintf(stderr, "[FAIL] --force with invalid shm name '/..' did not fail\n");
        return false;
    }

    char* argv_plus[] = {
        SHM_LOGGER_DAEMON_PATH, "-s", (char*)shm_name, "-r", "+100", "-o", (char*)log_path, nullptr
    };
    if (!run_daemon_expect_fail(argv_plus))
    {
        fprintf(stderr, "[FAIL] -r '+100' did not fail\n");
        return false;
    }

    char* argv_space[] = {
        SHM_LOGGER_DAEMON_PATH, "-s", (char*)shm_name, "-r", " 100", "-o", (char*)log_path, nullptr
    };
    if (!run_daemon_expect_fail(argv_space))
    {
        fprintf(stderr, "[FAIL] -r ' 100' did not fail\n");
        return false;
    }

    printf("[PASS] test_cli_validation\n");
    return true;
}

[[nodiscard]] static bool test_daemon_end_to_end(
    const char* shm_name,
    const char* log_path,
    const char* backup_path)
{
    (void)shm_unlink(shm_name);
    (void)unlink(log_path);
    (void)unlink(backup_path);

    auto daemon_pid = fork();
    if (daemon_pid < 0)
    {
        perror("fork");
        return false;
    }
    if (daemon_pid == 0)
    {
        char* argv[] = {
            SHM_LOGGER_DAEMON_PATH,
            "-s", (char*)shm_name,
            "-o", (char*)log_path,
            "-r", "1024",
            "-f", "50",
            nullptr,
        };
        execv(SHM_LOGGER_DAEMON_PATH, argv);
        _exit(127);
    }

    // Wait for daemon to create and publish the shared-memory ring.
    shm_logger_t* logger = nullptr;
    auto deadline = now_monotonic_sec() + WAIT_TIMEOUT_SEC;
    while (logger == nullptr)
    {
        errno = 0;
        logger = shm_logger_connect(shm_name);
        if (logger != nullptr)
        {
            break;
        }
        if (errno != ENOENT && errno != EPROTO)
        {
            fprintf(stderr, "[FAIL] shm_logger_connect failed: %s\n", strerror(errno));
            (void)kill(daemon_pid, SIGTERM);
            (void)wait_daemon_exit_zero(daemon_pid);
            return false;
        }
        if (now_monotonic_sec() > deadline)
        {
            fprintf(stderr, "[FAIL] timed out waiting for daemon shm '%s'\n", shm_name);
            (void)kill(daemon_pid, SIGKILL);
            (void)wait_daemon_exit_zero(daemon_pid);
            return false;
        }
        sleep_poll();
    }

    bool write_ok = true;
    static const char ctrl_msg[] = "alpha\r\nFORGED\x1b[31m\0beta";
    constexpr size_t ctrl_len = sizeof(ctrl_msg) - 1U;
    if (!shm_logger_write(logger, SHM_LOG_WARN, ctrl_msg, ctrl_len))
    {
        write_ok = false;
    }

    for (uint32_t i = 0U; i < NORMAL_MSG_COUNT && write_ok; ++i)
    {
        write_ok = shm_logger_logf(
            logger, SHM_LOG_INFO,
            "daemon-entry-%02" PRIu32 " padding=abcdefghijklmnopqrstuvwxyz0123456789",
            i);
    }

    // Wait for daemon to flush and rotate the first batch into backup_path.
    struct stat rot_st = {};
    auto rot_deadline = now_monotonic_sec() + WAIT_TIMEOUT_SEC;
    while (stat(backup_path, &rot_st) != 0 || rot_st.st_size == 0)
    {
        if (now_monotonic_sec() > rot_deadline)
        {
            fprintf(stderr, "[FAIL] timed out waiting for log rotation to '%s'\n", backup_path);
            write_ok = false;
            break;
        }
        sleep_poll();
    }

    // Push final sentinels immediately before SIGTERM to verify drain-on-exit.
    for (uint32_t i = 0U; i < SENTINEL_MSG_COUNT && write_ok; ++i)
    {
        write_ok = shm_logger_logf(
            logger, SHM_LOG_ERROR,
            "final-drain-sentinel-%02" PRIu32,
            i);
    }

    shm_logger_disconnect(logger);
    (void)kill(daemon_pid, SIGTERM);

    bool exited_ok = wait_daemon_exit_zero(daemon_pid);
    if (!write_ok || !exited_ok)
    {
        (void)shm_unlink(shm_name);
        return false;
    }

    // Confirm daemon unlinked the shared-memory segment.
    errno = 0;
    auto probe = shm_ring_open(shm_name);
    if (probe != nullptr || errno != ENOENT)
    {
        if (probe != nullptr)
        {
            shm_ring_close(probe, true);
        }
        fprintf(stderr, "[FAIL] daemon did not unlink shm '%s' (errno=%d)\n", shm_name, errno);
        return false;
    }

    char* backup_buf = nullptr;
    char* active_buf = nullptr;
    size_t backup_len = 0U;
    size_t active_len = 0U;
    bool files_ok = read_file_all(backup_path, &backup_buf, &backup_len) &&
        read_file_all(log_path, &active_buf, &active_len) &&
        backup_len > 0U && active_len > 0U;
    if (!files_ok)
    {
        fprintf(
            stderr,
            "[FAIL] rotation check failed (backup_len=%zu active_len=%zu)\n",
            backup_len, active_len);
        free(backup_buf);
        free(active_buf);
        return false;
    }

    bool ok = true;
    if (contains_forbidden_control_bytes(backup_buf, backup_len) ||
        contains_forbidden_control_bytes(active_buf, active_len))
    {
        ok = false;
    }

    auto combined = (char*)malloc(backup_len + active_len + 1U);
    if (combined == nullptr)
    {
        free(backup_buf);
        free(active_buf);
        return false;
    }
    memcpy(combined, backup_buf, backup_len);
    memcpy(combined + backup_len, active_buf, active_len);
    combined[backup_len + active_len] = '\0';

    if (strstr(combined, "alpha  FORGED [31m beta") == nullptr)
    {
        fprintf(stderr, "[FAIL] sanitized CRLF/control/NUL entry not found\n");
        ok = false;
    }
    if (strstr(combined, "\nFORGED") != nullptr)
    {
        fprintf(stderr, "[FAIL] forged newline injection detected\n");
        ok = false;
    }

    for (uint32_t i = 0U; i < NORMAL_MSG_COUNT && ok; ++i)
    {
        char needle[64] = {};
        snprintf(needle, sizeof(needle), "daemon-entry-%02" PRIu32 " ", i);
        if (strstr(combined, needle) == nullptr)
        {
            fprintf(stderr, "[FAIL] missing normal entry '%s'\n", needle);
            ok = false;
        }
    }
    for (uint32_t i = 0U; i < SENTINEL_MSG_COUNT && ok; ++i)
    {
        char needle[64] = {};
        snprintf(needle, sizeof(needle), "final-drain-sentinel-%02" PRIu32, i);
        if (strstr(combined, needle) == nullptr)
        {
            fprintf(stderr, "[FAIL] missing drained sentinel '%s'\n", needle);
            ok = false;
        }
    }

    free(combined);
    free(backup_buf);
    free(active_buf);

    if (ok)
    {
        printf(
            "[PASS] test_daemon_end_to_end (backup=%zuB active=%zuB)\n",
            backup_len, active_len);
    }
    return ok;
}

int main()
{
    char tmpdir[] = "/tmp/craft_shm_daemon_test_XXXXXX";
    if (mkdtemp(tmpdir) == nullptr)
    {
        perror("mkdtemp");
        return 1;
    }

    char shm_name[SHM_NAME_MAX_LEN] = {};
    snprintf(shm_name, sizeof(shm_name), "/craft_shm_daemon_%d", (int)getpid());

    char log_path[256] = {};
    char backup_path[260] = {};
    snprintf(log_path, sizeof(log_path), "%s/daemon.log", tmpdir);
    snprintf(backup_path, sizeof(backup_path), "%s/daemon.log.1", tmpdir);

    bool ok = test_cli_validation(log_path, shm_name) &&
        test_daemon_end_to_end(shm_name, log_path, backup_path);

    (void)shm_unlink(shm_name);
    (void)unlink(log_path);
    (void)unlink(backup_path);
    (void)rmdir(tmpdir);

    if (!ok)
    {
        return 1;
    }
    printf("All lab06_shm_daemon tests passed!\n");
    return 0;
}
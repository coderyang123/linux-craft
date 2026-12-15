#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "daemon.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static constexpr size_t PATH_BUF_SIZE = 128;

static uint32_t g_tests_run = 0;
static uint32_t g_tests_failed = 0;

#define TEST_CHECK(cond)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            (void)fprintf(stderr, "  [FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__,    \
                          #cond);                                                                  \
            return false;                                                                          \
        }                                                                                          \
    } while (false)

static void make_temp_pid_path(char* buf, size_t size, const char* tag)
{
    (void)snprintf(buf, size, "/tmp/craft_test_daemon_%s_%lld.pid", tag, (long long)getpid());
}

[[nodiscard]] static bool read_pid_from_file(const char* path, long long* out_pid)
{
    auto fp = fopen(path, "r");
    if (fp == nullptr)
    {
        return false;
    }
    long long pid_val = -1;
    auto matched = fscanf(fp, "%lld", &pid_val);
    (void)fclose(fp);
    if (matched != 1)
    {
        return false;
    }
    *out_pid = pid_val;
    return true;
}

[[nodiscard]] static bool test_pidfile_invalid_args()
{
    errno = 0;
    TEST_CHECK(craft_daemon_acquire_pidfile(nullptr) == CRAFT_DAEMON_INVALID_FD);
    TEST_CHECK(errno == EINVAL);

    errno = 0;
    TEST_CHECK(craft_daemon_acquire_pidfile("") == CRAFT_DAEMON_INVALID_FD);
    TEST_CHECK(errno == EINVAL);
    return true;
}

[[nodiscard]] static bool test_pidfile_exclusive_lock_and_reacquire()
{
    char pid_path[PATH_BUF_SIZE] = {};
    make_temp_pid_path(pid_path, sizeof(pid_path), "excl");
    (void)unlink(pid_path);

    // 1. Primary acquisition succeeds and records current PID.
    auto lock_fd = craft_daemon_acquire_pidfile(pid_path);
    TEST_CHECK(lock_fd != CRAFT_DAEMON_INVALID_FD);

    long long recorded_pid = 0;
    TEST_CHECK(read_pid_from_file(pid_path, &recorded_pid));
    TEST_CHECK(recorded_pid == (long long)getpid());

    // 2. Duplicate acquisition from a separate process must fail with EWOULDBLOCK/EAGAIN.
    auto child = fork();
    TEST_CHECK(child >= 0);
    if (child == 0)
    {
        // Close inherited FD (parent still holds the underlying OFD flock!).
        (void)close(lock_fd);
        errno = 0;
        auto dup_fd = craft_daemon_acquire_pidfile(pid_path);
        if (dup_fd != CRAFT_DAEMON_INVALID_FD)
        {
            (void)close(dup_fd);
            _exit(2);
        }
        if (errno != EWOULDBLOCK && errno != EAGAIN)
        {
            _exit(3);
        }
        _exit(0);
    }

    int status = 0;
    TEST_CHECK(waitpid(child, &status, 0) == child);
    TEST_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // Verify the failed duplicate did not truncate the active PID file.
    long long still_pid = 0;
    TEST_CHECK(read_pid_from_file(pid_path, &still_pid));
    TEST_CHECK(still_pid == (long long)getpid());

    // 3. Releasing lock removes the PID file and allows clean re-acquisition.
    craft_daemon_release_pidfile(lock_fd, pid_path);
    TEST_CHECK(access(pid_path, F_OK) != 0);

    auto reacquired_fd = craft_daemon_acquire_pidfile(pid_path);
    TEST_CHECK(reacquired_fd != CRAFT_DAEMON_INVALID_FD);
    craft_daemon_release_pidfile(reacquired_fd, pid_path);
    TEST_CHECK(access(pid_path, F_OK) != 0);

    return true;
}

[[nodiscard]] static bool test_signal_flag_apis()
{
    craft_daemon_reset_signals();
    TEST_CHECK(craft_daemon_install_signals());
    TEST_CHECK(!craft_daemon_should_stop());
    TEST_CHECK(!craft_daemon_consume_reload());

    // SIGHUP sets reload flag without triggering stop; consume clears it.
    TEST_CHECK(raise(SIGHUP) == 0);
    TEST_CHECK(!craft_daemon_should_stop());
    TEST_CHECK(craft_daemon_consume_reload());
    TEST_CHECK(!craft_daemon_consume_reload());

    // SIGTERM sets stop flag cleanly.
    TEST_CHECK(raise(SIGTERM) == 0);
    TEST_CHECK(craft_daemon_should_stop());

    craft_daemon_reset_signals();
    TEST_CHECK(!craft_daemon_should_stop());
    return true;
}

[[nodiscard]] static bool test_foreground_daemonize()
{
    char pid_path[PATH_BUF_SIZE] = {};
    make_temp_pid_path(pid_path, sizeof(pid_path), "fg");
    (void)unlink(pid_path);

    craft_daemon_reset_signals();
    const craft_daemon_config_t cfg = {
        .pid_file = pid_path,
        .work_dir = nullptr,
        .foreground = true,
        .log_file = nullptr,
    };

    auto lock_fd = CRAFT_DAEMON_INVALID_FD;
    TEST_CHECK(craft_daemonize(&cfg, &lock_fd));
    TEST_CHECK(lock_fd != CRAFT_DAEMON_INVALID_FD);

    // Second foreground daemonize against the same PID file must be rejected.
    auto dup_fd = CRAFT_DAEMON_INVALID_FD;
    TEST_CHECK(!craft_daemonize(&cfg, &dup_fd));
    TEST_CHECK(dup_fd == CRAFT_DAEMON_INVALID_FD);

    craft_daemon_release_pidfile(lock_fd, pid_path);
    TEST_CHECK(access(pid_path, F_OK) != 0);
    return true;
}

static void run_test(const char* name, bool (*fn)())
{
    ++g_tests_run;
    if (fn())
    {
        printf("[PASS] %s\n", name);
    }
    else
    {
        ++g_tests_failed;
        printf("[FAIL] %s\n", name);
    }
}

int main()
{
    printf("Running lab08_daemon_perf unit tests...\n");

    run_test("pidfile_invalid_args", test_pidfile_invalid_args);
    run_test("pidfile_exclusive_lock_and_reacquire", test_pidfile_exclusive_lock_and_reacquire);
    run_test("signal_flag_apis", test_signal_flag_apis);
    run_test("foreground_daemonize", test_foreground_daemonize);

    printf(
        "\nSummary: %u/%u passed\n",
        g_tests_run - g_tests_failed,
        g_tests_run
    );
    return g_tests_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

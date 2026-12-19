#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "daemon.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static constexpr size_t PATH_BUF_SIZE = 160;
static constexpr size_t LOG_READ_BUF_SIZE = 4'096;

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

[[nodiscard]] static bool file_contains(const char* path, const char* needle)
{
    auto fp = fopen(path, "r");
    if (fp == nullptr)
    {
        return false;
    }
    char buf[LOG_READ_BUF_SIZE] = {};
    auto n = fread(buf, 1, sizeof(buf) - 1, fp);
    (void)fclose(fp);
    buf[n] = '\0';
    return strstr(buf, needle) != nullptr;
}

static void sleep_ms(long ms)
{
    struct timespec req = {.tv_sec = ms / 1'000L, .tv_nsec = (ms % 1'000L) * 1'000'000L};
    while (nanosleep(&req, &req) != 0 && errno == EINTR)
    {
    }
}

[[nodiscard]] static bool wait_for_pid_exit(pid_t pid, int timeout_ms)
{
    for (int waited = 0; waited < timeout_ms; waited += 50)
    {
        if (kill(pid, 0) != 0 && errno == ESRCH)
        {
            return true;
        }
        sleep_ms(50);
    }
    return false;
}

[[nodiscard]] static bool test_pidfile_symlink_and_unlink_race()
{
    char real_path[PATH_BUF_SIZE] = {};
    char link_path[PATH_BUF_SIZE] = {};
    make_temp_pid_path(real_path, sizeof(real_path), "sym_target");
    make_temp_pid_path(link_path, sizeof(link_path), "sym_link");
    (void)unlink(link_path);
    (void)unlink(real_path);

    auto target_fd = open(real_path, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    TEST_CHECK(target_fd >= 0);
    (void)close(target_fd);
    TEST_CHECK(symlink(real_path, link_path) == 0);

    // O_NOFOLLOW must reject symlink PID files with ELOOP.
    errno = 0;
    TEST_CHECK(craft_daemon_acquire_pidfile(link_path) == CRAFT_DAEMON_INVALID_FD);
    TEST_CHECK(errno == ELOOP);

    (void)unlink(link_path);
    (void)unlink(real_path);

    // Unlink-while-locked: new acquisition creates and locks the current path inode cleanly.
    char race_path[PATH_BUF_SIZE] = {};
    make_temp_pid_path(race_path, sizeof(race_path), "race");
    (void)unlink(race_path);

    auto old_fd = craft_daemon_acquire_pidfile(race_path);
    TEST_CHECK(old_fd != CRAFT_DAEMON_INVALID_FD);
    struct stat st_old = {};
    TEST_CHECK(fstat(old_fd, &st_old) == 0);
    TEST_CHECK(unlink(race_path) == 0);

    auto new_fd = craft_daemon_acquire_pidfile(race_path);
    TEST_CHECK(new_fd != CRAFT_DAEMON_INVALID_FD);
    struct stat st_new = {};
    struct stat st_path = {};
    TEST_CHECK(fstat(new_fd, &st_new) == 0);
    TEST_CHECK(stat(race_path, &st_path) == 0);
    TEST_CHECK(st_new.st_ino == st_path.st_ino);
    TEST_CHECK(st_new.st_ino != st_old.st_ino);

    craft_daemon_release_pidfile(old_fd, nullptr);
    craft_daemon_release_pidfile(new_fd, race_path);
    return true;
}

[[nodiscard]] static bool test_background_readiness_pipe_duplicate_fails()
{
    char pid_path[PATH_BUF_SIZE] = {};
    make_temp_pid_path(pid_path, sizeof(pid_path), "bg_dup");
    (void)unlink(pid_path);

    auto held_fd = craft_daemon_acquire_pidfile(pid_path);
    TEST_CHECK(held_fd != CRAFT_DAEMON_INVALID_FD);

    auto child = fork();
    TEST_CHECK(child >= 0);
    if (child == 0)
    {
        (void)close(held_fd);
        const craft_daemon_config_t cfg = {
            .pid_file = pid_path,
            .work_dir = "/tmp",
            .foreground = false,
            .log_file = nullptr,
        };
        auto lock_fd = CRAFT_DAEMON_INVALID_FD;
        errno = 0;
        if (craft_daemonize(&cfg, &lock_fd))
        {
            craft_daemon_release_pidfile(lock_fd, pid_path);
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

    craft_daemon_release_pidfile(held_fd, pid_path);
    return true;
}

#ifdef CRAFT_DAEMON_DEMO_PATH
[[nodiscard]] static bool test_background_double_fork_startup_and_signals()
{
    char pid_path[PATH_BUF_SIZE] = {};
    char log_path[PATH_BUF_SIZE] = {};
    make_temp_pid_path(pid_path, sizeof(pid_path), "demo_bg");
    (void)snprintf(log_path, sizeof(log_path), "/tmp/craft_test_daemon_demo_bg_%lld.log",
                   (long long)getpid());
    (void)unlink(pid_path);
    (void)unlink(log_path);

    // 1. Launch daemon_demo in background mode with a very long interval (3600s).
    auto launcher = fork();
    TEST_CHECK(launcher >= 0);
    if (launcher == 0)
    {
        execl(CRAFT_DAEMON_DEMO_PATH, CRAFT_DAEMON_DEMO_PATH,
              "--pid-file", pid_path,
              "--log-file", log_path,
              "--work-dir", "/tmp",
              "--interval", "3600",
              (char*)nullptr);
        _exit(127);
    }
    int status = 0;
    TEST_CHECK(waitpid(launcher, &status, 0) == launcher);
    TEST_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // Readiness pipe guarantees PID file is already created and populated when parent exits 0.
    long long daemon_pid = 0;
    TEST_CHECK(read_pid_from_file(pid_path, &daemon_pid));
    TEST_CHECK(daemon_pid > 0);
    TEST_CHECK(kill((pid_t)daemon_pid, 0) == 0);

    // 2. Duplicate background launch must exit non-zero via readiness pipe.
    auto dup = fork();
    TEST_CHECK(dup >= 0);
    if (dup == 0)
    {
        auto devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0)
        {
            (void)dup2(devnull, STDERR_FILENO);
            (void)close(devnull);
        }
        execl(CRAFT_DAEMON_DEMO_PATH, CRAFT_DAEMON_DEMO_PATH,
              "--pid-file", pid_path,
              "--log-file", log_path,
              "--work-dir", "/tmp",
              "--interval", "3600",
              (char*)nullptr);
        _exit(127);
    }
    TEST_CHECK(waitpid(dup, &status, 0) == dup);
    TEST_CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 0);

    // 3. SIGHUP reload responds promptly even with interval=3600.
    TEST_CHECK(kill((pid_t)daemon_pid, SIGHUP) == 0);
    bool reloaded = false;
    for (int waited = 0; waited < 2'000; waited += 50)
    {
        if (file_contains(log_path, "Received SIGHUP"))
        {
            reloaded = true;
            break;
        }
        sleep_ms(50);
    }
    TEST_CHECK(reloaded);

    // 4. SIGTERM stops cleanly and removes PID file promptly even with interval=3600.
    TEST_CHECK(kill((pid_t)daemon_pid, SIGTERM) == 0);
    TEST_CHECK(wait_for_pid_exit((pid_t)daemon_pid, 3'000));
    TEST_CHECK(access(pid_path, F_OK) != 0);

    (void)unlink(log_path);
    return true;
}

[[nodiscard]] static bool test_daemon_demo_foreground_quick_stop()
{
    char pid_path[PATH_BUF_SIZE] = {};
    char log_path[PATH_BUF_SIZE] = {};
    make_temp_pid_path(pid_path, sizeof(pid_path), "demo_fg");
    (void)snprintf(log_path, sizeof(log_path), "/tmp/craft_test_daemon_demo_fg_%lld.log",
                   (long long)getpid());
    (void)unlink(pid_path);
    (void)unlink(log_path);

    auto child = fork();
    TEST_CHECK(child >= 0);
    if (child == 0)
    {
        execl(CRAFT_DAEMON_DEMO_PATH, CRAFT_DAEMON_DEMO_PATH,
              "--foreground",
              "--pid-file", pid_path,
              "--log-file", log_path,
              "--interval", "3600",
              (char*)nullptr);
        _exit(127);
    }

    long long daemon_pid = 0;
    bool ready = false;
    for (int waited = 0; waited < 2'000; waited += 25)
    {
        if (read_pid_from_file(pid_path, &daemon_pid) && daemon_pid == (long long)child)
        {
            ready = true;
            break;
        }
        sleep_ms(25);
    }
    TEST_CHECK(ready);

    // Reject leading '+' / whitespace in --interval.
    auto bad = fork();
    TEST_CHECK(bad >= 0);
    if (bad == 0)
    {
        auto devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0)
        {
            (void)dup2(devnull, STDERR_FILENO);
            (void)close(devnull);
        }
        execl(CRAFT_DAEMON_DEMO_PATH, CRAFT_DAEMON_DEMO_PATH,
              "--foreground", "--interval", "+5", (char*)nullptr);
        _exit(127);
    }
    int status = 0;
    TEST_CHECK(waitpid(bad, &status, 0) == bad);
    TEST_CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 0);

    TEST_CHECK(kill(child, SIGTERM) == 0);
    TEST_CHECK(waitpid(child, &status, 0) == child);
    TEST_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    TEST_CHECK(access(pid_path, F_OK) != 0);
    (void)unlink(log_path);
    return true;
}
#endif

#ifdef CRAFT_PERF_ARENA_PATH
[[nodiscard]] static bool test_perf_arena_checksum()
{
    int pfd[2] = {-1, -1};
    TEST_CHECK(pipe2(pfd, O_CLOEXEC) == 0);

    auto child = fork();
    TEST_CHECK(child >= 0);
    if (child == 0)
    {
        (void)close(pfd[0]);
        (void)dup2(pfd[1], STDOUT_FILENO);
        (void)close(pfd[1]);
        execl(CRAFT_PERF_ARENA_PATH, CRAFT_PERF_ARENA_PATH,
              "--mode=compare", "--bench=syscall", (char*)nullptr);
        _exit(127);
    }

    (void)close(pfd[1]);
    char buf[LOG_READ_BUF_SIZE] = {};
    size_t total = 0;
    while (total + 1 < sizeof(buf))
    {
        auto n = read(pfd[0], buf + total, sizeof(buf) - 1 - total);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }
        if (n == 0)
        {
            break;
        }
        total += (size_t)n;
    }
    (void)close(pfd[0]);
    buf[total] = '\0';

    int status = 0;
    TEST_CHECK(waitpid(child, &status, 0) == child);
    TEST_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    TEST_CHECK(strstr(buf, "Checksum match: OK") != nullptr);
    return true;
}
#endif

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
    run_test("pidfile_symlink_and_unlink_race", test_pidfile_symlink_and_unlink_race);
    run_test("signal_flag_apis", test_signal_flag_apis);
    run_test("foreground_daemonize", test_foreground_daemonize);
    run_test("background_readiness_pipe_duplicate_fails",
             test_background_readiness_pipe_duplicate_fails);
#ifdef CRAFT_DAEMON_DEMO_PATH
    run_test("background_double_fork_startup_and_signals",
             test_background_double_fork_startup_and_signals);
    run_test("daemon_demo_foreground_quick_stop", test_daemon_demo_foreground_quick_stop);
#endif
#ifdef CRAFT_PERF_ARENA_PATH
    run_test("perf_arena_checksum", test_perf_arena_checksum);
#endif

    printf(
        "\nSummary: %u/%u passed\n",
        g_tests_run - g_tests_failed,
        g_tests_run
    );
    return g_tests_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
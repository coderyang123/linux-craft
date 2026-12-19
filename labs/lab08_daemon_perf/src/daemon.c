#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "daemon.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static constexpr mode_t PIDFILE_MODE = 0644;
static constexpr mode_t LOGFILE_MODE = 0644;
static constexpr mode_t DAEMON_UMASK = 022;
static constexpr unsigned int FIRST_NON_STDIO_FD = 3U;
static constexpr int PIDFILE_MAX_ATTEMPTS = 8;

static_assert(ATOMIC_INT_LOCK_FREE == 2);

static _Atomic int g_stop_requested = 0;
static _Atomic int g_reload_requested = 0;

static void craft_signal_handler(int signo)
{
    if (signo == SIGTERM || signo == SIGINT)
    {
        atomic_store_explicit(&g_stop_requested, 1, memory_order_relaxed);
    }
    else if (signo == SIGHUP)
    {
        atomic_store_explicit(&g_reload_requested, 1, memory_order_relaxed);
    }
}

[[nodiscard]] static bool write_all(int fd, const char* buf, size_t len)
{
    size_t offset = 0;
    while (offset < len)
    {
        auto written = write(fd, buf + offset, len - offset);
        if (written < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (written == 0)
        {
            errno = EIO;
            return false;
        }
        offset += (size_t)written;
    }
    return true;
}

static void write_ready_status(int ready_wfd, int err)
{
    if (ready_wfd < 0)
    {
        return;
    }
    uint8_t byte = 0;
    if (err != 0)
    {
        byte = (err > 0 && err <= 255) ? (uint8_t)err : (uint8_t)EIO;
    }
    for (;;)
    {
        auto n = write(ready_wfd, &byte, sizeof(byte));
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        break;
    }
}

static void reap_child(pid_t pid)
{
    if (pid <= 0)
    {
        return;
    }
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR)
    {
    }
}

static void close_inherited_fds(int keep_fd)
{
    // Fast path on Linux 5.9+ (glibc 2.34+): close all FDs >= 3 except keep_fd.
    if (keep_fd >= (int)FIRST_NON_STDIO_FD)
    {
        bool ok = true;
        if (keep_fd > (int)FIRST_NON_STDIO_FD)
        {
            ok = (close_range(FIRST_NON_STDIO_FD, (unsigned int)keep_fd - 1U, 0) == 0);
        }
        if (ok && (unsigned int)keep_fd < ~0U)
        {
            ok = (close_range((unsigned int)keep_fd + 1U, ~0U, 0) == 0);
        }
        if (ok)
        {
            return;
        }
    }
    else if (close_range(FIRST_NON_STDIO_FD, ~0U, 0) == 0)
    {
        return;
    }

    // Fallback 1: iterate /proc/self/fd without imposing a fixed 65536 FD cap.
    auto dir = opendir("/proc/self/fd");
    if (dir != nullptr)
    {
        auto dir_fd = dirfd(dir);
        struct dirent* ent = nullptr;
        while ((ent = readdir(dir)) != nullptr)
        {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9')
            {
                continue;
            }
            char* end = nullptr;
            errno = 0;
            auto val = strtol(ent->d_name, &end, 10);
            if (errno != 0 || end == ent->d_name || *end != '\0' || val > INT_MAX)
            {
                continue;
            }
            auto fd = (int)val;
            if (fd < (int)FIRST_NON_STDIO_FD || fd == dir_fd || fd == keep_fd)
            {
                continue;
            }
            (void)close(fd);
        }
        (void)closedir(dir);
        return;
    }

    // Fallback 2: use RLIMIT_NOFILE when /proc/self/fd is unavailable.
    struct rlimit rl = {};
    unsigned long long limit = 0;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
    {
        limit = (unsigned long long)rl.rlim_cur;
    }
    else
    {
        auto max_fd = sysconf(_SC_OPEN_MAX);
        limit = (max_fd > 0) ? (unsigned long long)max_fd : (unsigned long long)CRAFT_DAEMON_CLOSE_FD_CAP;
    }
    if (limit > (unsigned long long)INT_MAX)
    {
        limit = (unsigned long long)INT_MAX;
    }
    for (unsigned long long fd = FIRST_NON_STDIO_FD; fd < limit; ++fd)
    {
        if ((int)fd == keep_fd)
        {
            continue;
        }
        (void)close((int)fd);
    }
}

[[nodiscard]] static bool redirect_stdio(const char* log_file)
{
    auto devnull_fd = open("/dev/null", O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (devnull_fd < 0)
    {
        return false;
    }

    if (dup2(devnull_fd, STDIN_FILENO) < 0)
    {
        auto saved_errno = errno;
        (void)close(devnull_fd);
        errno = saved_errno;
        return false;
    }

    auto out_fd = devnull_fd;
    auto log_fd = CRAFT_DAEMON_INVALID_FD;
    if (log_file != nullptr && log_file[0] != '\0')
    {
        log_fd = open(log_file, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW, LOGFILE_MODE);
        if (log_fd < 0)
        {
            auto saved_errno = errno;
            (void)close(devnull_fd);
            errno = saved_errno;
            return false;
        }
        out_fd = log_fd;
    }

    auto ok = (dup2(out_fd, STDOUT_FILENO) >= 0) && (dup2(out_fd, STDERR_FILENO) >= 0);
    auto saved_errno = errno;

    if (log_fd > STDERR_FILENO)
    {
        (void)close(log_fd);
    }
    if (devnull_fd > STDERR_FILENO)
    {
        (void)close(devnull_fd);
    }

    if (!ok)
    {
        errno = saved_errno;
        return false;
    }
    return true;
}

[[nodiscard]] bool craft_daemon_install_signals()
{
    struct sigaction sa = {};
    sa.sa_handler = craft_signal_handler;
    sigemptyset(&sa.sa_mask);
    // Keep SA_RESTART unset so blocking waits return EINTR promptly on SIGTERM/SIGHUP.
    sa.sa_flags = 0;

    if (sigaction(SIGTERM, &sa, nullptr) != 0)
    {
        return false;
    }
    if (sigaction(SIGINT, &sa, nullptr) != 0)
    {
        return false;
    }
    if (sigaction(SIGHUP, &sa, nullptr) != 0)
    {
        return false;
    }

    struct sigaction ign = {};
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    if (sigaction(SIGPIPE, &ign, nullptr) != 0)
    {
        return false;
    }

    return true;
}

[[nodiscard]] bool craft_daemon_should_stop()
{
    return atomic_load_explicit(&g_stop_requested, memory_order_relaxed) != 0;
}

[[nodiscard]] bool craft_daemon_consume_reload()
{
    return atomic_exchange_explicit(&g_reload_requested, 0, memory_order_relaxed) != 0;
}

void craft_daemon_reset_signals()
{
    atomic_store_explicit(&g_stop_requested, 0, memory_order_relaxed);
    atomic_store_explicit(&g_reload_requested, 0, memory_order_relaxed);
}

[[nodiscard]] int craft_daemon_acquire_pidfile(const char* pid_file)
{
    if (pid_file == nullptr || pid_file[0] == '\0')
    {
        errno = EINVAL;
        return CRAFT_DAEMON_INVALID_FD;
    }

    for (int attempt = 0; attempt < PIDFILE_MAX_ATTEMPTS; ++attempt)
    {
        // Never pass O_TRUNC here: truncating before flock would corrupt an active instance's PID file.
        auto fd = open(pid_file, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, PIDFILE_MODE);
        if (fd < 0)
        {
            return CRAFT_DAEMON_INVALID_FD;
        }

        int flock_rc = 0;
        do
        {
            flock_rc = flock(fd, LOCK_EX | LOCK_NB);
        }
        while (flock_rc != 0 && errno == EINTR);
        if (flock_rc != 0)
        {
            auto saved_errno = errno;
            (void)close(fd);
            errno = saved_errno;
            return CRAFT_DAEMON_INVALID_FD;
        }

        // Defend against unlink+recreate race between open() and flock().
        struct stat st_fd = {};
        if (fstat(fd, &st_fd) != 0)
        {
            auto saved_errno = errno;
            (void)flock(fd, LOCK_UN);
            (void)close(fd);
            errno = saved_errno;
            return CRAFT_DAEMON_INVALID_FD;
        }
        if (!S_ISREG(st_fd.st_mode))
        {
            (void)flock(fd, LOCK_UN);
            (void)close(fd);
            errno = EINVAL;
            return CRAFT_DAEMON_INVALID_FD;
        }

        struct stat st_path = {};
        if (stat(pid_file, &st_path) != 0)
        {
            auto saved_errno = errno;
            (void)flock(fd, LOCK_UN);
            (void)close(fd);
            if (saved_errno == ENOENT)
            {
                continue;
            }
            errno = saved_errno;
            return CRAFT_DAEMON_INVALID_FD;
        }
        if (st_fd.st_dev != st_path.st_dev || st_fd.st_ino != st_path.st_ino)
        {
            (void)flock(fd, LOCK_UN);
            (void)close(fd);
            continue;
        }

        if (ftruncate(fd, 0) != 0 || lseek(fd, 0, SEEK_SET) < 0)
        {
            auto saved_errno = errno;
            (void)flock(fd, LOCK_UN);
            (void)close(fd);
            errno = saved_errno;
            return CRAFT_DAEMON_INVALID_FD;
        }

        char buf[CRAFT_DAEMON_PID_BUF_SIZE] = {};
        auto len = snprintf(buf, sizeof(buf), "%lld\n", (long long)getpid());
        if (len <= 0 || (size_t)len >= sizeof(buf))
        {
            (void)flock(fd, LOCK_UN);
            (void)close(fd);
            errno = EIO;
            return CRAFT_DAEMON_INVALID_FD;
        }

        if (!write_all(fd, buf, (size_t)len))
        {
            auto saved_errno = errno;
            (void)flock(fd, LOCK_UN);
            (void)close(fd);
            errno = saved_errno;
            return CRAFT_DAEMON_INVALID_FD;
        }

        (void)fsync(fd);
        return fd;
    }

    errno = EAGAIN;
    return CRAFT_DAEMON_INVALID_FD;
}

void craft_daemon_release_pidfile(int lock_fd, const char* pid_file)
{
    // Unlink BEFORE unlocking so no racing new instance can have its fresh PID file deleted.
    if (pid_file != nullptr && pid_file[0] != '\0')
    {
        (void)unlink(pid_file);
    }
    if (lock_fd >= 0)
    {
        (void)flock(lock_fd, LOCK_UN);
        (void)close(lock_fd);
    }
}

[[nodiscard]] bool craft_daemonize(const craft_daemon_config_t* cfg, int* out_lock_fd)
{
    if (cfg == nullptr)
    {
        errno = EINVAL;
        return false;
    }
    if (out_lock_fd != nullptr)
    {
        *out_lock_fd = CRAFT_DAEMON_INVALID_FD;
    }

    auto ready_wfd = CRAFT_DAEMON_INVALID_FD;
    if (!cfg->foreground)
    {
        // 0. Readiness pipe: grandchild writes 0 on success or errno byte on startup failure.
        int ready_pipe[2] = {CRAFT_DAEMON_INVALID_FD, CRAFT_DAEMON_INVALID_FD};
        if (pipe2(ready_pipe, O_CLOEXEC) != 0)
        {
            return false;
        }

        // 1. First fork: detach from parent shell and guarantee child is not a PGID leader.
        auto first_pid = fork();
        if (first_pid < 0)
        {
            auto saved_errno = errno;
            (void)close(ready_pipe[0]);
            (void)close(ready_pipe[1]);
            errno = saved_errno;
            return false;
        }
        if (first_pid > 0)
        {
            (void)close(ready_pipe[1]);
            uint8_t status = 0;
            ssize_t n = 0;
            do
            {
                n = read(ready_pipe[0], &status, sizeof(status));
            }
            while (n < 0 && errno == EINTR);
            (void)close(ready_pipe[0]);
            reap_child(first_pid);

            if (n == (ssize_t)sizeof(status) && status == 0)
            {
                _exit(EXIT_SUCCESS);
            }
            errno = (n == (ssize_t)sizeof(status) && status != 0) ? (int)status : EIO;
            return false;
        }

        (void)close(ready_pipe[0]);
        ready_wfd = ready_pipe[1];

        // 2. Create a new session with no controlling terminal.
        if (setsid() < 0)
        {
            write_ready_status(ready_wfd, errno);
            (void)close(ready_wfd);
            _exit(EXIT_FAILURE);
        }

        // 3. Ignore SIGHUP while session leader exits before second fork.
        struct sigaction ign_hup = {};
        ign_hup.sa_handler = SIG_IGN;
        sigemptyset(&ign_hup.sa_mask);
        if (sigaction(SIGHUP, &ign_hup, nullptr) != 0)
        {
            write_ready_status(ready_wfd, errno);
            (void)close(ready_wfd);
            _exit(EXIT_FAILURE);
        }

        // 4. Second fork: grandchild is not a session leader and can never reacquire a TTY.
        auto second_pid = fork();
        if (second_pid < 0)
        {
            write_ready_status(ready_wfd, errno);
            (void)close(ready_wfd);
            _exit(EXIT_FAILURE);
        }
        if (second_pid > 0)
        {
            // Close write end in session leader so EOF is visible if grandchild crashes.
            (void)close(ready_wfd);
            _exit(EXIT_SUCCESS);
        }

        // Ensure readiness write FD cannot collide with STDIN/STDOUT/STDERR redirection.
        if (ready_wfd <= STDERR_FILENO)
        {
            auto moved = fcntl(ready_wfd, F_DUPFD_CLOEXEC, (int)FIRST_NON_STDIO_FD);
            if (moved < 0)
            {
                write_ready_status(ready_wfd, errno);
                (void)close(ready_wfd);
                _exit(EXIT_FAILURE);
            }
            (void)close(ready_wfd);
            ready_wfd = moved;
        }

        // 5. Restrict default file creation mask and detach from mount points.
        umask(DAEMON_UMASK);
        const char* target_dir =
            (cfg->work_dir != nullptr && cfg->work_dir[0] != '\0') ? cfg->work_dir : "/";
        if (chdir(target_dir) != 0)
        {
            write_ready_status(ready_wfd, errno);
            (void)close(ready_wfd);
            _exit(EXIT_FAILURE);
        }

        // 6. Close inherited file descriptors (preserving ready_wfd) and redirect stdio.
        close_inherited_fds(ready_wfd);
        if (!redirect_stdio(cfg->log_file))
        {
            write_ready_status(ready_wfd, errno);
            (void)close(ready_wfd);
            _exit(EXIT_FAILURE);
        }
    }
    else if (cfg->work_dir != nullptr && cfg->work_dir[0] != '\0')
    {
        if (chdir(cfg->work_dir) != 0)
        {
            return false;
        }
    }

    // 7. Acquire exclusive PID file lock in the final daemon process.
    auto lock_fd = CRAFT_DAEMON_INVALID_FD;
    if (cfg->pid_file != nullptr && cfg->pid_file[0] != '\0')
    {
        lock_fd = craft_daemon_acquire_pidfile(cfg->pid_file);
        if (lock_fd == CRAFT_DAEMON_INVALID_FD)
        {
            if (ready_wfd != CRAFT_DAEMON_INVALID_FD)
            {
                write_ready_status(ready_wfd, errno);
                (void)close(ready_wfd);
                _exit(EXIT_FAILURE);
            }
            return false;
        }
    }

    // 8. Install graceful stop/reload signal handlers.
    if (!craft_daemon_install_signals())
    {
        auto saved_errno = errno;
        if (lock_fd != CRAFT_DAEMON_INVALID_FD)
        {
            craft_daemon_release_pidfile(lock_fd, cfg->pid_file);
        }
        if (ready_wfd != CRAFT_DAEMON_INVALID_FD)
        {
            write_ready_status(ready_wfd, saved_errno);
            (void)close(ready_wfd);
            _exit(EXIT_FAILURE);
        }
        errno = saved_errno;
        return false;
    }

    if (ready_wfd != CRAFT_DAEMON_INVALID_FD)
    {
        write_ready_status(ready_wfd, 0);
        (void)close(ready_wfd);
    }

    if (out_lock_fd != nullptr)
    {
        *out_lock_fd = lock_fd;
    }
    return true;
}
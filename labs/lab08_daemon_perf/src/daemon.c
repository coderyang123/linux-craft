#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "daemon.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static constexpr mode_t PIDFILE_MODE = 0644;
static constexpr mode_t LOGFILE_MODE = 0644;
static constexpr unsigned int FIRST_NON_STDIO_FD = 3U;

static volatile sig_atomic_t g_stop_requested = 0;
static volatile sig_atomic_t g_reload_requested = 0;

static void craft_signal_handler(int signo)
{
    if (signo == SIGTERM || signo == SIGINT)
    {
        g_stop_requested = 1;
    }
    else if (signo == SIGHUP)
    {
        g_reload_requested = 1;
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
        offset += (size_t)written;
    }
    return true;
}

static void close_inherited_fds()
{
    // Fast path on Linux 5.9+ (glibc 2.34+): close all FDs >= 3 in a single syscall.
    if (close_range(FIRST_NON_STDIO_FD, ~0U, 0) == 0)
    {
        return;
    }

    // Fallback path when close_range is unavailable, capped against huge RLIMIT_NOFILE.
    auto max_fd = sysconf(_SC_OPEN_MAX);
    unsigned int limit = CRAFT_DAEMON_CLOSE_FD_CAP;
    if (max_fd > 0 && (unsigned long)max_fd < (unsigned long)CRAFT_DAEMON_CLOSE_FD_CAP)
    {
        limit = (unsigned int)max_fd;
    }
    for (unsigned int fd = FIRST_NON_STDIO_FD; fd < limit; ++fd)
    {
        (void)close((int)fd);
    }
}

[[nodiscard]] static bool redirect_stdio(const char* log_file)
{
    auto devnull_fd = open("/dev/null", O_RDWR);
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
        log_fd = open(log_file, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, LOGFILE_MODE);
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
    return g_stop_requested != 0;
}

[[nodiscard]] bool craft_daemon_consume_reload()
{
    if (g_reload_requested != 0)
    {
        g_reload_requested = 0;
        return true;
    }
    return false;
}

void craft_daemon_reset_signals()
{
    g_stop_requested = 0;
    g_reload_requested = 0;
}

[[nodiscard]] int craft_daemon_acquire_pidfile(const char* pid_file)
{
    if (pid_file == nullptr || pid_file[0] == '\0')
    {
        errno = EINVAL;
        return CRAFT_DAEMON_INVALID_FD;
    }

    // Never pass O_TRUNC here: truncating before flock would corrupt an active instance's PID file.
    auto fd = open(pid_file, O_CREAT | O_RDWR | O_CLOEXEC, PIDFILE_MODE);
    if (fd < 0)
    {
        return CRAFT_DAEMON_INVALID_FD;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) != 0)
    {
        auto saved_errno = errno;
        (void)close(fd);
        errno = saved_errno;
        return CRAFT_DAEMON_INVALID_FD;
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

    if (!cfg->foreground)
    {
        // 1. First fork: detach from parent shell and guarantee child is not a PGID leader.
        auto first_pid = fork();
        if (first_pid < 0)
        {
            return false;
        }
        if (first_pid > 0)
        {
            _exit(EXIT_SUCCESS);
        }

        // 2. Create a new session with no controlling terminal.
        if (setsid() < 0)
        {
            return false;
        }

        // 3. Ignore SIGHUP while session leader exits before second fork.
        struct sigaction ign_hup = {};
        ign_hup.sa_handler = SIG_IGN;
        sigemptyset(&ign_hup.sa_mask);
        if (sigaction(SIGHUP, &ign_hup, nullptr) != 0)
        {
            return false;
        }

        // 4. Second fork: grandchild is not a session leader and can never reacquire a TTY.
        auto second_pid = fork();
        if (second_pid < 0)
        {
            return false;
        }
        if (second_pid > 0)
        {
            _exit(EXIT_SUCCESS);
        }

        // 5. Reset file creation mask and detach from mount points.
        umask(0);
        const char* target_dir =
            (cfg->work_dir != nullptr && cfg->work_dir[0] != '\0') ? cfg->work_dir : "/";
        if (chdir(target_dir) != 0)
        {
            return false;
        }

        // 6. Close inherited file descriptors and redirect stdio.
        close_inherited_fds();
        if (!redirect_stdio(cfg->log_file))
        {
            return false;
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
        errno = saved_errno;
        return false;
    }

    if (out_lock_fd != nullptr)
    {
        *out_lock_fd = lock_fd;
    }
    return true;
}

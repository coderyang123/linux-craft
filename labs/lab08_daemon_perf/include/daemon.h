#ifndef CRAFT_DAEMON_H
#define CRAFT_DAEMON_H

#include <stddef.h>
#include <stdint.h>

// Execution mode for daemon startup.
enum CraftDaemonMode : uint8_t
{
    CRAFT_DAEMON_MODE_BACKGROUND = 0,
    CRAFT_DAEMON_MODE_FOREGROUND = 1,
};

static constexpr int CRAFT_DAEMON_INVALID_FD = -1;
static constexpr size_t CRAFT_DAEMON_PID_BUF_SIZE = 32;
static constexpr unsigned int CRAFT_DAEMON_CLOSE_FD_CAP = 65'536U;

typedef struct
{
    const char* pid_file; // Path to exclusive flock-protected PID file (optional if nullptr)
    const char* work_dir; // Working directory; defaults to "/" in background mode
    bool foreground; // true: systemd/container foreground mode; false: double-fork daemon
    const char* log_file; // Background stdout/stderr destination (defaults to /dev/null)
} craft_daemon_config_t;

// Atomically opens/creates pid_file with O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW,
// acquires a non-blocking exclusive flock(LOCK_EX | LOCK_NB), verifies the locked FD
// still matches the path inode (retrying on unlink race), truncates, and writes the
// current process PID. Returns an open lock FD on success (keep open for process
// lifetime), or CRAFT_DAEMON_INVALID_FD on failure with errno preserved.
[[nodiscard]] int craft_daemon_acquire_pidfile(const char* pid_file);

// Unlinks pid_file while still holding the exclusive lock, then unlocks and closes lock_fd.
void craft_daemon_release_pidfile(int lock_fd, const char* pid_file);

// Transitions the process according to cfg:
// - Background mode: classic double-fork with an O_CLOEXEC readiness pipe, setsid(),
//   umask(022), chdir(), FD cleanup, stdio redirection to /dev/null or log_file.
//   The original parent blocks on the readiness pipe until the grandchild finishes
//   initializing (including PID lock and signal installation): on success the parent
//   exits with EXIT_SUCCESS; on failure the parent reaps the first child, sets errno,
//   and returns false.
// - Foreground mode: stays attached to parent/systemd, optionally chdir(work_dir).
// In both modes, acquires cfg->pid_file (if provided) and installs signal handlers.
[[nodiscard]] bool craft_daemonize(const craft_daemon_config_t* cfg, int* out_lock_fd);

// Installs async-signal-safe handlers for SIGTERM, SIGINT, SIGHUP and ignores SIGPIPE.
[[nodiscard]] bool craft_daemon_install_signals();

// Returns true once SIGTERM or SIGINT has been received.
[[nodiscard]] bool craft_daemon_should_stop();

// Atomically checks and clears the pending SIGHUP reload flag.
// Returns true if a reload was requested since the last call.
[[nodiscard]] bool craft_daemon_consume_reload();

// Resets internal stop/reload signal flags to false (primarily for unit tests).
void craft_daemon_reset_signals();

#endif // CRAFT_DAEMON_H
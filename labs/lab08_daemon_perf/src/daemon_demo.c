#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "daemon.h"

#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static constexpr long DEFAULT_INTERVAL_SEC = 5;
static constexpr long MAX_INTERVAL_SEC = 3'600;
static constexpr long SLEEP_SLICE_MS = 100;
static constexpr long NS_PER_MS = 1'000'000L;
static constexpr size_t TIME_BUF_SIZE = 32;
static constexpr size_t LOG_MSG_BUF_SIZE = 256;

static const char DEFAULT_PID_FILE[] = "/tmp/craft_daemon_demo.pid";
static const char DEFAULT_BG_LOG_FILE[] = "/tmp/craft_daemon_demo.log";

static void print_usage(const char* prog)
{
    printf(
        "Usage: %s [OPTIONS]\n"
        "\n"
        "Options:\n"
        "  -f, --foreground       Run in foreground (systemd/container mode)\n"
        "  -p, --pid-file PATH    PID file path (default: %s)\n"
        "  -l, --log-file PATH    Log file path (default in background: %s)\n"
        "  -w, --work-dir PATH    Working directory (default in background: /)\n"
        "  -i, --interval SEC     Heartbeat interval in seconds (1..3600, default: %ld)\n"
        "  -h, --help             Show this help message\n",
        prog,
        DEFAULT_PID_FILE,
        DEFAULT_BG_LOG_FILE,
        DEFAULT_INTERVAL_SEC
    );
}

static void format_timestamp(char* buf, size_t size)
{
    auto now = time(nullptr);
    struct tm tm_now = {};
    if (localtime_r(&now, &tm_now) != nullptr)
    {
        (void)strftime(buf, size, "%Y-%m-%d %H:%M:%S", &tm_now);
    }
    else if (size > 0)
    {
        buf[0] = '\0';
    }
}

static void log_line(FILE* out, const char* level, const char* message)
{
    char ts[TIME_BUF_SIZE] = {};
    format_timestamp(ts, sizeof(ts));
    (void)fprintf(out, "[%s] [%-5s] [pid=%lld] %s\n", ts, level, (long long)getpid(), message);
    (void)fflush(out);
}

int main(int argc, char* argv[])
{
    craft_daemon_config_t cfg = {
        .pid_file = DEFAULT_PID_FILE,
        .work_dir = nullptr,
        .foreground = false,
        .log_file = nullptr,
    };
    long interval_sec = DEFAULT_INTERVAL_SEC;

    static const struct option LONG_OPTS[] = {
        {"foreground", no_argument, nullptr, 'f'},
        {"pid-file", required_argument, nullptr, 'p'},
        {"log-file", required_argument, nullptr, 'l'},
        {"work-dir", required_argument, nullptr, 'w'},
        {"interval", required_argument, nullptr, 'i'},
        {"help", no_argument, nullptr, 'h'},
        {},
    };

    int opt = 0;
    while ((opt = getopt_long(argc, argv, "fp:l:w:i:h", LONG_OPTS, nullptr)) != -1)
    {
        switch (opt)
        {
        case 'f':
            cfg.foreground = true;
            break;
        case 'p':
            cfg.pid_file = optarg;
            break;
        case 'l':
            cfg.log_file = optarg;
            break;
        case 'w':
            cfg.work_dir = optarg;
            break;
        case 'i':
            {
                if (optarg == nullptr || optarg[0] < '0' || optarg[0] > '9')
                {
                    (void)fprintf(stderr, "Invalid --interval value: '%s'\n",
                                  optarg != nullptr ? optarg : "");
                    return EXIT_FAILURE;
                }
                char* end = nullptr;
                errno = 0;
                auto parsed = strtol(optarg, &end, 10);
                if (errno != 0 || end == optarg || *end != '\0' || parsed < 1 ||
                    parsed > MAX_INTERVAL_SEC)
                {
                    (void)fprintf(stderr, "Invalid --interval value: '%s'\n", optarg);
                    return EXIT_FAILURE;
                }
                interval_sec = parsed;
                break;
            }
        case 'h':
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (!cfg.foreground && cfg.log_file == nullptr)
    {
        cfg.log_file = DEFAULT_BG_LOG_FILE;
    }

    auto lock_fd = CRAFT_DAEMON_INVALID_FD;
    if (!craft_daemonize(&cfg, &lock_fd))
    {
        auto err = errno;
        if (err == EWOULDBLOCK || err == EAGAIN)
        {
            (void)fprintf(
                stderr,
                "[ERROR] Another instance already holds PID lock: %s\n",
                cfg.pid_file
            );
        }
        else
        {
            (void)fprintf(stderr, "[ERROR] craft_daemonize failed: %s\n", strerror(err));
        }
        return EXIT_FAILURE;
    }

    FILE* log_stream = stdout;
    FILE* opened_log = nullptr;
    if (cfg.foreground && cfg.log_file != nullptr && cfg.log_file[0] != '\0')
    {
        opened_log = fopen(cfg.log_file, "a");
        if (opened_log == nullptr)
        {
            (void)fprintf(
                stderr,
                "[ERROR] Failed to open log file '%s': %s\n",
                cfg.log_file,
                strerror(errno)
            );
            craft_daemon_release_pidfile(lock_fd, cfg.pid_file);
            return EXIT_FAILURE;
        }
        log_stream = opened_log;
    }

    const enum CraftDaemonMode mode =
        cfg.foreground ? CRAFT_DAEMON_MODE_FOREGROUND : CRAFT_DAEMON_MODE_BACKGROUND;

    char msg[LOG_MSG_BUF_SIZE] = {};
    (void)snprintf(
        msg,
        sizeof(msg),
        "Daemon started (mode=%s, pid_file=%s, interval=%lds). Send SIGHUP to reload, SIGTERM to stop.",
        mode == CRAFT_DAEMON_MODE_FOREGROUND ? "foreground" : "background",
        cfg.pid_file,
        interval_sec
    );
    log_line(log_stream, "INFO", msg);

    uint64_t reload_generation = 1;
    uint64_t heartbeat_count = 0;
    bool pending_reload = false;

    while (!craft_daemon_should_stop())
    {
        if (pending_reload || craft_daemon_consume_reload())
        {
            pending_reload = false;
            ++reload_generation;
            (void)snprintf(
                msg,
                sizeof(msg),
                "Received SIGHUP: reloaded configuration cleanly (generation=%" PRIu64 ")",
                reload_generation
            );
            log_line(log_stream, "INFO", msg);
        }

        ++heartbeat_count;
        (void)snprintf(
            msg,
            sizeof(msg),
            "Heartbeat #%" PRIu64 " alive (config_gen=%" PRIu64 ")",
            heartbeat_count,
            reload_generation
        );
        log_line(log_stream, "INFO", msg);

        // Sleep in 100 ms slices so SIGTERM/SIGHUP is noticed promptly even for long intervals.
        const long total_slices = interval_sec * (1'000L / SLEEP_SLICE_MS);
        for (long s = 0; s < total_slices; ++s)
        {
            if (craft_daemon_should_stop())
            {
                break;
            }
            if (craft_daemon_consume_reload())
            {
                pending_reload = true;
                break;
            }
            struct timespec req = {.tv_sec = 0, .tv_nsec = SLEEP_SLICE_MS * NS_PER_MS};
            if (nanosleep(&req, nullptr) != 0 && errno == EINTR)
            {
                if (craft_daemon_consume_reload())
                {
                    pending_reload = true;
                }
                break;
            }
        }
    }

    (void)snprintf(
        msg,
        sizeof(msg),
        "Received stop signal: shutting down gracefully after %" PRIu64 " heartbeats.",
        heartbeat_count
    );
    log_line(log_stream, "INFO", msg);

    if (opened_log != nullptr)
    {
        (void)fclose(opened_log);
    }
    craft_daemon_release_pidfile(lock_fd, cfg.pid_file);
    return EXIT_SUCCESS;
}
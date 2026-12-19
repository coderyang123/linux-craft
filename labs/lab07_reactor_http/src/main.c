#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "http_server.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static_assert(ATOMIC_POINTER_LOCK_FREE == 2);

static volatile sig_atomic_t g_stop_requested = 0;
static _Atomic(http_server_t*) g_active_server =
nullptr;

static void on_shutdown_signal(int)
{
    g_stop_requested = 1;
    // Safe in signal context: http_server_stop() -> el_stop() performs only a lock-free atomic store.
    auto srv = atomic_load_explicit(&g_active_server, memory_order_acquire);
    if (srv != nullptr)
    {
        http_server_stop(srv);
    }
}

static void print_usage(const char* prog)
{
    fprintf(stderr,
            "Usage: %s [--bind <ipv4>] [--port <1-65535>] [--root <doc_root>] [--timeout <seconds>]\n"
            "Options:\n"
            "  -b, --bind <ipv4>       IPv4 listen address (default: 0.0.0.0)\n"
            "  -p, --port <port>       TCP listen port (default: %u)\n"
            "  -r, --root <dir>        Static document root directory (optional)\n"
            "  -t, --timeout <sec>     Idle connection timeout in seconds (default: %u)\n"
            "  -h, --help              Show this help message\n",
            prog, (unsigned)HTTP_DEFAULT_PORT, (unsigned)HTTP_DEFAULT_TIMEOUT_SEC);
}

[[nodiscard]] static bool parse_u32_range(const char* arg,
                                          unsigned long min_val,
                                          unsigned long max_val,
                                          unsigned long* out)
{
    if (arg == nullptr || arg[0] < '0' || arg[0] > '9')
    {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    auto val = strtoul(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0')
    {
        return false;
    }
    if (val < min_val || val > max_val)
    {
        return false;
    }
    *out = val;
    return true;
}

[[nodiscard]] static bool install_signal_handlers()
{
    struct sigaction sa = {};
    sa.sa_handler = on_shutdown_signal;
    sigemptyset(&sa.sa_mask);
    // Intentionally omit SA_RESTART so epoll_wait returns EINTR immediately on shutdown signal.
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, nullptr) < 0)
    {
        return false;
    }
    if (sigaction(SIGTERM, &sa, nullptr) < 0)
    {
        return false;
    }

    // Ignore SIGPIPE here (rather than in the library) so sendfile() yields EPIPE on closed peers.
    struct sigaction ign = {};
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    if (sigaction(SIGPIPE, &ign, nullptr) < 0)
    {
        return false;
    }
    return true;
}

int main(int argc, char* argv[])
{
    http_server_config_t cfg = {};
    cfg.bind_addr = nullptr;
    cfg.port = HTTP_DEFAULT_PORT;
    cfg.doc_root = nullptr;
    cfg.idle_timeout_sec = HTTP_DEFAULT_TIMEOUT_SEC;

    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0)
        {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        }
        if ((strcmp(argv[i], "--bind") == 0 || strcmp(argv[i], "-b") == 0) && i + 1 < argc)
        {
            cfg.bind_addr = argv[++i];
            continue;
        }
        if ((strcmp(argv[i], "--port") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc)
        {
            unsigned long parsed = 0;
            if (!parse_u32_range(argv[++i], 1, 65'535, &parsed))
            {
                fprintf(stderr, "Invalid --port value: %s\n", argv[i]);
                return EXIT_FAILURE;
            }
            cfg.port = (uint16_t)parsed;
            continue;
        }
        if ((strcmp(argv[i], "--root") == 0 || strcmp(argv[i], "-r") == 0) && i + 1 < argc)
        {
            cfg.doc_root = argv[++i];
            continue;
        }
        if ((strcmp(argv[i], "--timeout") == 0 || strcmp(argv[i], "-t") == 0) && i + 1 < argc)
        {
            unsigned long parsed = 0;
            if (!parse_u32_range(argv[++i], 1, 86'400, &parsed))
            {
                fprintf(stderr, "Invalid --timeout value: %s\n", argv[i]);
                return EXIT_FAILURE;
            }
            cfg.idle_timeout_sec = (uint32_t)parsed;
            continue;
        }
        fprintf(stderr, "Unknown or incomplete option: %s\n", argv[i]);
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    auto srv = http_server_create(&cfg);
    if (srv == nullptr)
    {
        fprintf(stderr, "Failed to initialize HTTP server on port %u: %s\n",
                (unsigned)cfg.port, strerror(errno));
        return EXIT_FAILURE;
    }

    atomic_store_explicit(&g_active_server, srv, memory_order_release);
    if (!install_signal_handlers())
    {
        fprintf(stderr, "Failed to install signal handlers: %s\n", strerror(errno));
        atomic_store_explicit(&g_active_server, nullptr, memory_order_release);
        http_server_destroy(srv);
        return EXIT_FAILURE;
    }

    printf("[craft-reactor] listening on %s:%u (idle timeout: %us, doc_root: %s)\n",
           (cfg.bind_addr != nullptr && cfg.bind_addr[0] != '\0') ? cfg.bind_addr : "0.0.0.0",
           (unsigned)http_server_port(srv),
           (unsigned)cfg.idle_timeout_sec,
           (cfg.doc_root != nullptr) ? cfg.doc_root : "<disabled>");
    printf("[craft-reactor] endpoints: GET /health, GET /stats, GET|POST /echo%s\n",
           (cfg.doc_root != nullptr) ? ", GET <static files>" : "");
    fflush(stdout);

    auto rc = g_stop_requested ? 0 : http_server_run(srv);

    atomic_store_explicit(&g_active_server, nullptr, memory_order_release);
    auto stats = http_server_get_stats(srv);
    printf("\n[craft-reactor] shutting down cleanly | total_conns=%" PRIu64
           " total_requests=%" PRIu64 " bytes_sent=%" PRIu64
           " timed_out=%" PRIu64 "\n",
           stats.total_conns, stats.total_requests,
           stats.bytes_sent, stats.timed_out_conns);

    http_server_destroy(srv);
    return (rc == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
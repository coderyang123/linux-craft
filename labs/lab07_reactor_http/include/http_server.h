#ifndef CRAFT_REACTOR_HTTP_SERVER_H
#define CRAFT_REACTOR_HTTP_SERVER_H

#include <stddef.h>
#include <stdint.h>

static constexpr uint16_t HTTP_DEFAULT_PORT = 8'080;
static constexpr uint32_t HTTP_DEFAULT_TIMEOUT_SEC = 30;
static constexpr size_t HTTP_MAX_CONNS = 65'536;
static constexpr int HTTP_LISTEN_BACKLOG = 4'096;
static constexpr uint32_t HTTP_TIMER_TICK_MS = 1'000;

static_assert(HTTP_DEFAULT_TIMEOUT_SEC > 0);
static_assert(HTTP_MAX_CONNS >= 1'024);

typedef struct http_server http_server_t;

typedef struct http_server_config
{
    const char* bind_addr; // IPv4 literal (e.g. "127.0.0.1"); nullptr binds INADDR_ANY
    uint16_t port;
    const char* doc_root;
    uint32_t idle_timeout_sec;
} http_server_config_t;

typedef struct http_server_stats
{
    uint64_t active_conns;
    uint64_t total_conns;
    uint64_t total_requests;
    uint64_t bytes_sent;
    uint64_t timed_out_conns;
} http_server_stats_t;

// Note: sendfile() does not accept MSG_NOSIGNAL, so callers should ignore SIGPIPE
// (e.g., install SIG_IGN for SIGPIPE) before running the server to avoid termination
// when a peer closes mid-transfer.
[[nodiscard]] http_server_t* http_server_create(const http_server_config_t* cfg);
void http_server_destroy(http_server_t* srv);

[[nodiscard]] int http_server_run(http_server_t* srv);
void http_server_stop(http_server_t* srv);

[[nodiscard]] uint16_t http_server_port(const http_server_t* srv);
[[nodiscard]] http_server_stats_t http_server_get_stats(const http_server_t* srv);

#endif // CRAFT_REACTOR_HTTP_SERVER_H
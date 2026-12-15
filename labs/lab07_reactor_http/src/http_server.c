#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "http_server.h"

#include "buffer.h"
#include "event_loop.h"
#include "http_parser.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static constexpr size_t CONN_READ_CHUNK = 4'096;
static constexpr size_t CONN_INIT_BUF_CAP = 4'096;
static constexpr size_t SENDFILE_CHUNK_SIZE = 262'144;
static constexpr int64_t NS_PER_SECOND = 1'000'000'000LL;
static constexpr size_t STATIC_PATH_MAX = 4'096;

typedef struct http_conn
{
    int fd;
    http_server_t* server;
    craft_buf_t read_buf;
    craft_buf_t write_buf;
    http_parser_t parser;
    http_request_t req;
    int file_fd;
    off_t file_offset;
    size_t file_remaining;
    int64_t last_active_ns;
    bool close_after_write;
    bool want_write;
    struct http_conn* prev;
    struct http_conn* next;
} http_conn_t;

struct http_server
{
    event_loop_t* loop;
    int listen_fd;
    uint16_t bound_port;
    uint32_t idle_timeout_sec;
    char* doc_root;
    size_t doc_root_len;
    http_conn_t* conn_head;
    http_conn_t* conn_tail;
    http_server_stats_t stats;
};

static void conn_list_append(http_server_t* srv, http_conn_t* conn)
{
    conn->prev = srv->conn_tail;
    conn->next = nullptr;
    if (srv->conn_tail != nullptr)
    {
        srv->conn_tail->next = conn;
    }
    else
    {
        srv->conn_head = conn;
    }
    srv->conn_tail = conn;
}

static void conn_list_remove(http_server_t* srv, http_conn_t* conn)
{
    if (conn->prev != nullptr)
    {
        conn->prev->next = conn->next;
    }
    else
    {
        srv->conn_head = conn->next;
    }
    if (conn->next != nullptr)
    {
        conn->next->prev = conn->prev;
    }
    else
    {
        srv->conn_tail = conn->prev;
    }
    conn->prev = nullptr;
    conn->next = nullptr;
}

static void conn_touch(http_conn_t* conn)
{
    auto srv = conn->server;
    conn->last_active_ns = el_monotonic_now_ns();
    if (srv->conn_tail == conn)
    {
        return;
    }
    conn_list_remove(srv, conn);
    conn_list_append(srv, conn);
}

static void close_conn(http_conn_t* conn)
{
    if (conn == nullptr)
    {
        return;
    }
    auto srv = conn->server;
    conn_list_remove(srv, conn);
    if (srv->stats.active_conns > 0)
    {
        srv->stats.active_conns--;
    }

    if (conn->file_fd >= 0)
    {
        close(conn->file_fd);
        conn->file_fd = -1;
    }
    el_del_fd(srv->loop, conn->fd);
    close(conn->fd);

    buf_free(&conn->read_buf);
    buf_free(&conn->write_buf);
    http_request_reset(&conn->req);
    free(conn);
}

[[nodiscard]] static const char* mime_type_for_path(const char* path)
{
    const char* dot = strrchr(path, '.');
    if (dot == nullptr)
    {
        return "application/octet-stream";
    }
    if (strcmp(dot, ".html") == 0 || strcmp(dot, ".htm") == 0)
    {
        return "text/html; charset=utf-8";
    }
    if (strcmp(dot, ".css") == 0)
    {
        return "text/css; charset=utf-8";
    }
    if (strcmp(dot, ".js") == 0)
    {
        return "application/javascript; charset=utf-8";
    }
    if (strcmp(dot, ".json") == 0)
    {
        return "application/json; charset=utf-8";
    }
    if (strcmp(dot, ".txt") == 0 || strcmp(dot, ".md") == 0)
    {
        return "text/plain; charset=utf-8";
    }
    if (strcmp(dot, ".png") == 0)
    {
        return "image/png";
    }
    if (strcmp(dot, ".jpg") == 0 || strcmp(dot, ".jpeg") == 0)
    {
        return "image/jpeg";
    }
    if (strcmp(dot, ".svg") == 0)
    {
        return "image/svg+xml";
    }
    if (strcmp(dot, ".ico") == 0)
    {
        return "image/x-icon";
    }
    return "application/octet-stream";
}

[[nodiscard]] static bool queue_simple_response(http_conn_t* conn,
                                                int status_code,
                                                const char* reason,
                                                const char* content_type,
                                                const void* body,
                                                size_t body_len,
                                                bool include_body,
                                                bool keep_alive)
{
    const char* conn_hdr = keep_alive ? "keep-alive" : "close";
    if (!buf_append_fmt(&conn->write_buf,
                        "HTTP/1.1 %d %s\r\n"
                        "Server: craft-reactor/1.0\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: %s\r\n"
                        "\r\n",
                        status_code, reason, content_type, body_len, conn_hdr))
    {
        return false;
    }
    if (include_body && body_len > 0)
    {
        if (!buf_append(&conn->write_buf, body, body_len))
        {
            return false;
        }
    }
    return true;
}

static void queue_error_response(http_conn_t* conn,
                                 int status_code,
                                 const char* reason,
                                 const char* msg,
                                 bool keep_alive)
{
    auto msg_len = strlen(msg);
    if (!queue_simple_response(conn, status_code, reason,
                               "text/plain; charset=utf-8",
                               msg, msg_len,
                               conn->req.method != HTTP_METHOD_HEAD,
                               keep_alive))
    {
        conn->close_after_write = true;
    }
}

static void serve_static_file(http_conn_t* conn)
{
    auto srv = conn->server;
    const http_request_t* req = &conn->req;

    if (srv->doc_root == nullptr)
    {
        queue_error_response(conn, 404, "Not Found", "404 Not Found\n", req->keep_alive);
        return;
    }
    if (req->method != HTTP_METHOD_GET && req->method != HTTP_METHOD_HEAD)
    {
        queue_error_response(conn, 405, "Method Not Allowed",
                             "405 Method Not Allowed\n", req->keep_alive);
        return;
    }
    if (!http_path_is_safe(req->path))
    {
        queue_error_response(conn, 403, "Forbidden", "403 Forbidden\n", false);
        conn->close_after_write = true;
        return;
    }

    const char* rel_path = (strcmp(req->path, "/") == 0) ? "/index.html" : req->path;
    char candidate[STATIC_PATH_MAX];
    auto written = snprintf(candidate, sizeof(candidate), "%s%s", srv->doc_root, rel_path);
    if (written < 0 || (size_t)written >= sizeof(candidate))
    {
        queue_error_response(conn, 414, "URI Too Long", "414 URI Too Long\n", req->keep_alive);
        return;
    }

    auto resolved = realpath(candidate, nullptr);
    if (resolved == nullptr)
    {
        queue_error_response(conn, 404, "Not Found", "404 Not Found\n", req->keep_alive);
        return;
    }

    // Defense-in-depth: ensure symlink or relative resolution cannot escape doc_root.
    bool is_fs_root = (srv->doc_root_len == 1 && srv->doc_root[0] == '/');
    bool inside_root = is_fs_root ||
    ((strncmp(resolved, srv->doc_root, srv->doc_root_len) == 0) &&
        (resolved[srv->doc_root_len] == '/' || resolved[srv->doc_root_len] == '\0'));
    if (!inside_root)
    {
        free(resolved);
        queue_error_response(conn, 403, "Forbidden", "403 Forbidden\n", false);
        conn->close_after_write = true;
        return;
    }

    auto ffd = open(resolved, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (ffd < 0)
    {
        free(resolved);
        queue_error_response(conn, 404, "Not Found", "404 Not Found\n", req->keep_alive);
        return;
    }

    struct stat st = {};
    if (fstat(ffd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0)
    {
        close(ffd);
        free(resolved);
        queue_error_response(conn, 403, "Forbidden", "403 Forbidden\n", req->keep_alive);
        return;
    }

    auto file_size = (size_t)st.st_size;
    const char* mime = mime_type_for_path(resolved);
    free(resolved);

    const char* conn_hdr = req->keep_alive ? "keep-alive" : "close";
    if (!buf_append_fmt(&conn->write_buf,
                        "HTTP/1.1 200 OK\r\n"
                        "Server: craft-reactor/1.0\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: %s\r\n"
                        "\r\n",
                        mime, file_size, conn_hdr))
    {
        close(ffd);
        conn->close_after_write = true;
        return;
    }

    if (req->method == HTTP_METHOD_GET && file_size > 0)
    {
        conn->file_fd = ffd;
        conn->file_offset = 0;
        conn->file_remaining = file_size;
    }
    else
    {
        close(ffd);
    }
}

static void handle_request(http_conn_t* conn)
{
    auto srv = conn->server;
    const http_request_t* req = &conn->req;
    bool send_body = (req->method != HTTP_METHOD_HEAD);

    if (strcmp(req->path, "/health") == 0)
    {
        if (req->method != HTTP_METHOD_GET && req->method != HTTP_METHOD_HEAD)
        {
            queue_error_response(conn, 405, "Method Not Allowed",
                                 "405 Method Not Allowed\n", req->keep_alive);
            return;
        }
        static const char HEALTH_BODY[] = "{\"status\":\"ok\"}\n";
        if (!queue_simple_response(conn, 200, "OK", "application/json",
                                   HEALTH_BODY, sizeof(HEALTH_BODY) - 1,
                                   send_body, req->keep_alive))
        {
            conn->close_after_write = true;
        }
        return;
    }

    if (strcmp(req->path, "/stats") == 0)
    {
        if (req->method != HTTP_METHOD_GET && req->method != HTTP_METHOD_HEAD)
        {
            queue_error_response(conn, 405, "Method Not Allowed",
                                 "405 Method Not Allowed\n", req->keep_alive);
            return;
        }
        char body[512];
        auto n = snprintf(body, sizeof(body),
                          "{\"active_connections\":%" PRIu64
                          ",\"total_connections\":%" PRIu64
                          ",\"total_requests\":%" PRIu64
                          ",\"bytes_sent\":%" PRIu64
                          ",\"timed_out_connections\":%" PRIu64 "}\n",
                          srv->stats.active_conns,
                          srv->stats.total_conns,
                          srv->stats.total_requests,
                          srv->stats.bytes_sent,
                          srv->stats.timed_out_conns);
        if (n < 0 || (size_t)n >= sizeof(body) ||
            !queue_simple_response(conn, 200, "OK", "application/json",
                                   body, (size_t)n, send_body, req->keep_alive))
        {
            conn->close_after_write = true;
        }
        return;
    }

    if (strcmp(req->path, "/echo") == 0)
    {
        if (req->body_len > 0 && req->body != nullptr)
        {
            if (!queue_simple_response(conn, 200, "OK", "text/plain; charset=utf-8",
                                       req->body, req->body_len,
                                       send_body, req->keep_alive))
            {
                conn->close_after_write = true;
            }
        }
        else if (req->query[0] != '\0')
        {
            if (!queue_simple_response(conn, 200, "OK", "text/plain; charset=utf-8",
                                       req->query, strlen(req->query),
                                       send_body, req->keep_alive))
            {
                conn->close_after_write = true;
            }
        }
        else
        {
            static const char EMPTY_ECHO[] = "echo: empty\n";
            if (!queue_simple_response(conn, 200, "OK", "text/plain; charset=utf-8",
                                       EMPTY_ECHO, sizeof(EMPTY_ECHO) - 1,
                                       send_body, req->keep_alive))
            {
                conn->close_after_write = true;
            }
        }
        return;
    }

    serve_static_file(conn);
}

static void process_requests(http_conn_t* conn)
{
    while (conn->file_fd < 0 && !conn->close_after_write && buf_readable(&conn->read_buf) > 0)
    {
        size_t consumed = 0;
        auto res = http_parse_request(&conn->parser, &conn->req,
                                      buf_peek(&conn->read_buf),
                                      buf_readable(&conn->read_buf),
                                      &consumed);
        buf_consume(&conn->read_buf, consumed);

        if (res == HTTP_PARSE_INCOMPLETE)
        {
            break;
        }
        if (res == HTTP_PARSE_ERROR)
        {
            queue_error_response(conn, 400, "Bad Request", "400 Bad Request\n", false);
            conn->close_after_write = true;
            break;
        }

        conn->server->stats.total_requests++;
        handle_request(conn);

        bool keep = conn->req.keep_alive && !conn->close_after_write;
        http_request_reset(&conn->req);
        http_parser_init(&conn->parser);

        if (!keep)
        {
            conn->close_after_write = true;
            break;
        }
    }
}

[[nodiscard]] static bool flush_write(http_conn_t* conn)
{
    auto srv = conn->server;

    while (buf_readable(&conn->write_buf) > 0)
    {
        auto n = send(conn->fd, buf_peek(&conn->write_buf),
                      buf_readable(&conn->write_buf), MSG_NOSIGNAL);
        if (n > 0)
        {
            buf_consume(&conn->write_buf, (size_t)n);
            srv->stats.bytes_sent += (uint64_t)n;
            conn_touch(conn);
        }
        else if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                break;
            }
            close_conn(conn);
            return false;
        }
        else
        {
            break;
        }
    }

    if (buf_readable(&conn->write_buf) == 0 && conn->file_fd >= 0)
    {
        while (conn->file_remaining > 0)
        {
            auto to_send = (conn->file_remaining < SENDFILE_CHUNK_SIZE)
                               ? conn->file_remaining
                               : SENDFILE_CHUNK_SIZE;
            auto n = sendfile(conn->fd, conn->file_fd, &conn->file_offset, to_send);
            if (n > 0)
            {
                conn->file_remaining -= (size_t)n;
                srv->stats.bytes_sent += (uint64_t)n;
                conn_touch(conn);
            }
            else if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    break;
                }
                close_conn(conn);
                return false;
            }
            else
            {
                // Underlying file shrunk before expected EOF.
                conn->file_remaining = 0;
                break;
            }
        }
        if (conn->file_remaining == 0)
        {
            close(conn->file_fd);
            conn->file_fd = -1;
            conn->file_offset = 0;
        }
    }

    bool has_pending = (buf_readable(&conn->write_buf) > 0) || (conn->file_fd >= 0);
    if (!has_pending && conn->close_after_write)
    {
        close_conn(conn);
        return false;
    }

    if (has_pending != conn->want_write)
    {
        uint32_t ev_mask = EPOLLIN | EPOLLET | EPOLLRDHUP | (has_pending ? EPOLLOUT : 0u);
        if (!el_mod_fd(srv->loop, conn->fd, ev_mask))
        {
            close_conn(conn);
            return false;
        }
        conn->want_write = has_pending;
    }
    return true;
}

static void on_conn_event(int, uint32_t events, void* user_data)
{
    auto conn = (http_conn_t*)user_data;
    if (conn == nullptr)
    {
        return;
    }

    if ((events & EPOLLERR) != 0u)
    {
        close_conn(conn);
        return;
    }

    if ((events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) != 0u)
    {
        bool peer_eof = false;
        uint8_t tmp[CONN_READ_CHUNK];
        for (;;)
        {
            auto n = recv(conn->fd, tmp, sizeof(tmp), 0);
            if (n > 0)
            {
                conn_touch(conn);
                if (!buf_append(&conn->read_buf, tmp, (size_t)n))
                {
                    close_conn(conn);
                    return;
                }
            }
            else if (n == 0)
            {
                peer_eof = true;
                break;
            }
            else
            {
                if (errno == EINTR)
                {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    break;
                }
                close_conn(conn);
                return;
            }
        }

        process_requests(conn);
        if (!flush_write(conn))
        {
            return;
        }

        if (peer_eof)
        {
            bool has_pending = (buf_readable(&conn->write_buf) > 0) || (conn->file_fd >= 0);
            if (!has_pending)
            {
                close_conn(conn);
                return;
            }
            conn->close_after_write = true;
        }
    }

    if ((events & EPOLLOUT) != 0u)
    {
        if (!flush_write(conn))
        {
            return;
        }
        if (conn->file_fd < 0 && !conn->close_after_write && buf_readable(&conn->read_buf) > 0)
        {
            process_requests(conn);
            if (!flush_write(conn))
            {
                return;
            }
        }
    }
}

static void on_listen_event(int lfd, uint32_t, void* user_data)
{
    auto srv = (http_server_t*)user_data;
    if (srv == nullptr)
    {
        return;
    }

    for (;;)
    {
        struct sockaddr_in peer = {};
        socklen_t peer_len = sizeof(peer);
        auto cfd = accept4(lfd, (struct sockaddr*)&peer, &peer_len,
                           SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                break;
            }
            if (errno == ECONNABORTED || errno == EPROTO)
            {
                continue;
            }
            break;
        }

        if (srv->stats.active_conns >= HTTP_MAX_CONNS)
        {
            close(cfd);
            continue;
        }

        int nodelay = 1;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        auto conn = (http_conn_t*)calloc(1, sizeof(http_conn_t));
        if (conn == nullptr)
        {
            close(cfd);
            continue;
        }
        conn->fd = cfd;
        conn->server = srv;
        conn->file_fd = -1;
        conn->last_active_ns = el_monotonic_now_ns();
        http_parser_init(&conn->parser);
        http_request_init(&conn->req);

        if (!buf_init(&conn->read_buf, CONN_INIT_BUF_CAP) ||
            !buf_init(&conn->write_buf, CONN_INIT_BUF_CAP))
        {
            buf_free(&conn->read_buf);
            buf_free(&conn->write_buf);
            free(conn);
            close(cfd);
            continue;
        }

        if (!el_add_fd(srv->loop, cfd, EPOLLIN | EPOLLET | EPOLLRDHUP, on_conn_event, conn))
        {
            buf_free(&conn->read_buf);
            buf_free(&conn->write_buf);
            free(conn);
            close(cfd);
            continue;
        }

        conn_list_append(srv, conn);
        srv->stats.active_conns++;
        srv->stats.total_conns++;
    }
}

static void on_idle_timer(void* user_data)
{
    auto srv = (http_server_t*)user_data;
    if (srv == nullptr)
    {
        return;
    }

    auto now_ns = el_monotonic_now_ns();
    auto timeout_ns = (int64_t)srv->idle_timeout_sec * NS_PER_SECOND;

    auto curr = srv->conn_head;
    while (curr != nullptr)
    {
        auto next = curr->next;
        if (now_ns - curr->last_active_ns < timeout_ns)
        {
            break;
        }
        srv->stats.timed_out_conns++;
        close_conn(curr);
        curr = next;
    }
}

[[nodiscard]] static int create_listen_socket(uint16_t port, uint16_t* out_bound_port)
{
    auto lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0)
    {
        return -1;
    }

    int opt = 1;
    if (setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0 ||
        setsockopt(lfd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) < 0 ||
        setsockopt(lfd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt)) < 0)
    {
        close(lfd);
        return -1;
    }

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) < 0)
    {
        close(lfd);
        return -1;
    }

    if (listen(lfd, HTTP_LISTEN_BACKLOG) < 0)
    {
        close(lfd);
        return -1;
    }

    struct sockaddr_in bound = {};
    socklen_t bound_len = sizeof(bound);
    if (getsockname(lfd, (struct sockaddr*)&bound, &bound_len) == 0 && out_bound_port != nullptr)
    {
        *out_bound_port = ntohs(bound.sin_port);
    }

    return lfd;
}

http_server_t* http_server_create(const http_server_config_t* cfg)
{
    // Ignore SIGPIPE so writing/sendfile to a peer-closed socket yields EPIPE instead of killing us.
    struct sigaction sa = {};
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPIPE, &sa, nullptr);

    auto srv = (http_server_t*)calloc(1, sizeof(http_server_t));
    if (srv == nullptr)
    {
        return nullptr;
    }
    srv->listen_fd = -1;

    uint16_t port = (cfg != nullptr) ? cfg->port : HTTP_DEFAULT_PORT;
    uint32_t timeout_sec = (cfg != nullptr && cfg->idle_timeout_sec > 0)
                               ? cfg->idle_timeout_sec
                               : HTTP_DEFAULT_TIMEOUT_SEC;
    srv->idle_timeout_sec = timeout_sec;

    if (cfg != nullptr && cfg->doc_root != nullptr && cfg->doc_root[0] != '\0')
    {
        srv->doc_root = realpath(cfg->doc_root, nullptr);
        if (srv->doc_root == nullptr)
        {
            http_server_destroy(srv);
            return nullptr;
        }
        struct stat st = {};
        if (stat(srv->doc_root, &st) < 0 || !S_ISDIR(st.st_mode))
        {
            http_server_destroy(srv);
            return nullptr;
        }
        srv->doc_root_len = strlen(srv->doc_root);
        // Strip trailing slash unless doc_root is "/".
        if (srv->doc_root_len > 1 && srv->doc_root[srv->doc_root_len - 1] == '/')
        {
            srv->doc_root[srv->doc_root_len - 1] = '\0';
            srv->doc_root_len--;
        }
    }

    srv->loop = el_create();
    if (srv->loop == nullptr)
    {
        http_server_destroy(srv);
        return nullptr;
    }

    srv->listen_fd = create_listen_socket(port, &srv->bound_port);
    if (srv->listen_fd < 0)
    {
        http_server_destroy(srv);
        return nullptr;
    }

    if (!el_add_fd(srv->loop, srv->listen_fd, EPOLLIN | EPOLLET, on_listen_event, srv))
    {
        http_server_destroy(srv);
        return nullptr;
    }

    if (!el_set_periodic_timer(srv->loop, HTTP_TIMER_TICK_MS, on_idle_timer, srv))
    {
        http_server_destroy(srv);
        return nullptr;
    }

    return srv;
}

void http_server_destroy(http_server_t* srv)
{
    if (srv == nullptr)
    {
        return;
    }

    while (srv->conn_head != nullptr)
    {
        close_conn(srv->conn_head);
    }

    if (srv->listen_fd >= 0)
    {
        if (srv->loop != nullptr)
        {
            el_del_fd(srv->loop, srv->listen_fd);
        }
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }

    el_destroy(srv->loop);
    srv->loop = nullptr;

    free(srv->doc_root);
    srv->doc_root = nullptr;

    free(srv);
}

int http_server_run(http_server_t* srv)
{
    if (srv == nullptr || srv->loop == nullptr)
    {
        return -1;
    }
    return el_run(srv->loop);
}

void http_server_stop(http_server_t* srv)
{
    if (srv != nullptr && srv->loop != nullptr)
    {
        el_stop(srv->loop);
    }
}

uint16_t http_server_port(const http_server_t* srv)
{
    if (srv == nullptr)
    {
        return 0;
    }
    return srv->bound_port;
}

http_server_stats_t http_server_get_stats(const http_server_t* srv)
{
    if (srv == nullptr)
    {
        return (http_server_stats_t)
        {
        };
    }
    return srv->stats;
}

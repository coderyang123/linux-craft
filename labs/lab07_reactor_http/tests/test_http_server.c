#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "buffer.h"
#include "http_server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static constexpr size_t BIG_FILE_SIZE = 524'288;
static constexpr size_t TRUNC_FILE_SIZE = 8'388'608;
static constexpr uint32_t IDLE_TIMEOUT_SEC = 2;

static int g_failures = 0;

static void check_cond(bool cond, const char* expr, const char* file, int line)
{
    if (!cond)
    {
        fprintf(stderr, "  [FAIL] %s:%d: assertion failed: %s\n", file, line, expr);
        g_failures++;
    }
}

#define EXPECT(expr) check_cond((expr), #expr, __FILE__, __LINE__)

typedef struct server_thread_arg
{
    http_server_t* srv;
    int rc;
} server_thread_arg_t;

static void* server_thread_main(void* raw)
{
    auto arg = (server_thread_arg_t*)raw;
    arg->rc = http_server_run(arg->srv);
    return nullptr;
}

[[nodiscard]] static bool send_all(int fd, const void* data, size_t len)
{
    auto p = (const uint8_t*)data;
    size_t sent = 0;
    while (sent < len)
    {
        auto n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

[[nodiscard]] static int connect_loopback(uint16_t port, int rcvbuf_bytes)
{
    auto fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        return -1;
    }
    if (rcvbuf_bytes > 0)
    {
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf_bytes, sizeof(rcvbuf_bytes));
    }
    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1 ||
        connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

[[nodiscard]] static bool recv_until_eof(int fd, craft_buf_t* out)
{
    uint8_t tmp[16'384];
    for (;;)
    {
        auto n = recv(fd, tmp, sizeof(tmp), 0);
        if (n > 0)
        {
            if (!buf_append(out, tmp, (size_t)n))
            {
                return false;
            }
        }
        else if (n == 0)
        {
            return true;
        }
        else
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
    }
}

[[nodiscard]] static bool recv_one_http_response(int fd, craft_buf_t* out, size_t* out_total)
{
    uint8_t tmp[4'096];
    size_t header_end = 0;
    size_t content_len = 0;
    bool have_headers = false;

    for (;;)
    {
        if (!have_headers)
        {
            auto data = (const char*)buf_peek(out);
            auto avail = buf_readable(out);
            for (size_t i = 0; i + 3 < avail; ++i)
            {
                if (data[i] == '\r' && data[i + 1] == '\n' &&
                    data[i + 2] == '\r' && data[i + 3] == '\n')
                {
                    header_end = i + 4;
                    have_headers = true;
                    auto cl = strstr(data, "Content-Length: ");
                    if (cl != nullptr && (size_t)(cl - data) < header_end)
                    {
                        content_len = strtoul(cl + 16, nullptr, 10);
                    }
                    break;
                }
            }
        }
        if (have_headers && buf_readable(out) >= header_end + content_len)
        {
            if (out_total != nullptr)
            {
                *out_total = header_end + content_len;
            }
            return true;
        }
        auto n = recv(fd, tmp, sizeof(tmp), 0);
        if (n > 0)
        {
            if (!buf_append(out, tmp, (size_t)n))
            {
                return false;
            }
        }
        else if (n == 0)
        {
            return false;
        }
        else if (errno != EINTR)
        {
            return false;
        }
    }
}

[[nodiscard]] static bool write_pattern_file(const char* path, size_t len)
{
    auto fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        return false;
    }
    uint8_t chunk[16'384];
    size_t written_total = 0;
    while (written_total < len)
    {
        auto want = (len - written_total < sizeof(chunk)) ? (len - written_total) : sizeof(chunk);
        for (size_t i = 0; i < want; ++i)
        {
            chunk[i] = (uint8_t)((written_total + i) & 0x7Fu);
        }
        size_t off = 0;
        while (off < want)
        {
            auto n = write(fd, chunk + off, want - off);
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                close(fd);
                return false;
            }
            off += (size_t)n;
        }
        written_total += want;
    }
    close(fd);
    return true;
}

static bool send_simple_and_check(uint16_t port, const char* req, const char* must_contain)
{
    auto fd = connect_loopback(port, 0);
    if (fd < 0)
    {
        return false;
    }
    bool ok = send_all(fd, req, strlen(req));
    craft_buf_t rx = {};
    ok = ok && buf_init(&rx, 4'096) && recv_until_eof(fd, &rx) && buf_append(&rx, "", 1);
    if (ok && must_contain != nullptr)
    {
        ok = (strstr((const char*)buf_peek(&rx), must_contain) != nullptr);
    }
    buf_free(&rx);
    close(fd);
    return ok;
}

int main()
{
    struct sigaction ign = {};
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    EXPECT(sigaction(SIGPIPE, &ign, nullptr) == 0);

    char doc_root[] = "/tmp/craft_http_doc_XXXXXX";
    char outside_dir[] = "/tmp/craft_http_out_XXXXXX";
    EXPECT(mkdtemp(doc_root) != nullptr);
    EXPECT(mkdtemp(outside_dir) != nullptr);

    char index_path[256] = {};
    char space_path[256] = {};
    char big_path[256] = {};
    char trunc_path[256] = {};
    char secret_path[256] = {};
    char symlink_path[256] = {};

    snprintf(index_path, sizeof(index_path), "%s/index.html", doc_root);
    snprintf(space_path, sizeof(space_path), "%s/hello world.txt", doc_root);
    snprintf(big_path, sizeof(big_path), "%s/big.bin", doc_root);
    snprintf(trunc_path, sizeof(trunc_path), "%s/trunc.bin", doc_root);
    snprintf(secret_path, sizeof(secret_path), "%s/secret.txt", outside_dir);
    snprintf(symlink_path, sizeof(symlink_path), "%s/escape.txt", doc_root);

    const char* index_body = "<h1>craft</h1>\n";
    const char* space_body = "space-decoded-ok\n";
    const char* secret_body = "TOP-SECRET\n";

    auto fd_idx = open(index_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    EXPECT(fd_idx >= 0 && write(fd_idx, index_body, strlen(index_body)) == (ssize_t)strlen(index_body));
    if (fd_idx >= 0) close(fd_idx);

    auto fd_spc = open(space_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    EXPECT(fd_spc >= 0 && write(fd_spc, space_body, strlen(space_body)) == (ssize_t)strlen(space_body));
    if (fd_spc >= 0) close(fd_spc);

    auto fd_sec = open(secret_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    EXPECT(fd_sec >= 0 && write(fd_sec, secret_body, strlen(secret_body)) == (ssize_t)strlen(secret_body));
    if (fd_sec >= 0) close(fd_sec);

    EXPECT(symlink(secret_path, symlink_path) == 0);
    EXPECT(write_pattern_file(big_path, BIG_FILE_SIZE));
    EXPECT(write_pattern_file(trunc_path, TRUNC_FILE_SIZE));

    http_server_config_t cfg = {
        .bind_addr = "127.0.0.1",
        .port = 0,
        .doc_root = doc_root,
        .idle_timeout_sec = IDLE_TIMEOUT_SEC,
    };
    auto srv = http_server_create(&cfg);
    EXPECT(srv != nullptr);
    if (srv == nullptr)
    {
        return EXIT_FAILURE;
    }
    auto port = http_server_port(srv);
    EXPECT(port > 0);

    server_thread_arg_t targ = {.srv = srv, .rc = -1};
    pthread_t srv_tid = {};
    EXPECT(pthread_create(&srv_tid, nullptr, server_thread_main, &targ) == 0);

    // 1. /health, /stats, /echo (GET query & POST body, including >256 KiB read budget test).
    printf("[TEST] endpoints_health_stats_echo\n");
    EXPECT(send_simple_and_check(port,
        "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "{\"status\":\"ok\"}\n"));
    EXPECT(send_simple_and_check(port,
        "GET /stats HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "\"total_requests\":"));
    EXPECT(send_simple_and_check(port,
        "GET /echo?msg=hi HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "msg=hi"));
    EXPECT(send_simple_and_check(port,
        "POST /echo HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 11\r\nConnection: close\r\n\r\nhello-world",
        "hello-world"));

    // Large POST body (512 KiB > 256 KiB per-tick read budget) verifies EPOLLET re-arm never stalls.
    {
        constexpr size_t LARGE_BODY = 524'288;
        craft_buf_t req = {};
        craft_buf_t rx = {};
        EXPECT(buf_init(&req, LARGE_BODY + 256));
        EXPECT(buf_init(&rx, LARGE_BODY + 1'024));
        EXPECT(buf_append_fmt(&req,
            "POST /echo HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
            LARGE_BODY));
        auto body = (uint8_t*)malloc(LARGE_BODY);
        EXPECT(body != nullptr);
        if (body != nullptr)
        {
            memset(body, 'Z', LARGE_BODY);
            EXPECT(buf_append(&req, body, LARGE_BODY));
            auto fd = connect_loopback(port, 0);
            EXPECT(fd >= 0);
            if (fd >= 0)
            {
                EXPECT(send_all(fd, buf_peek(&req), buf_readable(&req)));
                EXPECT(recv_until_eof(fd, &rx));
                EXPECT(buf_append(&rx, "", 1));
                auto sep = strstr((const char*)buf_peek(&rx), "\r\n\r\n");
                EXPECT(sep != nullptr);
                if (sep != nullptr)
                {
                    auto body_start = (const uint8_t*)(sep + 4);
                    auto got_len = buf_readable(&rx) - 1 - (size_t)(body_start - buf_peek(&rx));
                    EXPECT(got_len == LARGE_BODY);
                    if (got_len == LARGE_BODY)
                    {
                        EXPECT(memcmp(body_start, body, LARGE_BODY) == 0);
                    }
                }
                close(fd);
            }
            free(body);
        }
        buf_free(&req);
        buf_free(&rx);
    }

    // 2. Percent-decoding %20, traversal rejection, symlink escape rejection, 405/501/400.
    printf("[TEST] static_security_and_status_codes\n");
    EXPECT(send_simple_and_check(port,
        "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        index_body));
    EXPECT(send_simple_and_check(port,
        "GET /hello%20world.txt HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        space_body));
    EXPECT(send_simple_and_check(port,
        "GET /../etc/passwd HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "400 Bad Request"));
    EXPECT(send_simple_and_check(port,
        "GET /%2e%2e/etc/passwd HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "400 Bad Request"));
    EXPECT(send_simple_and_check(port,
        "GET /a%2fb HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "400 Bad Request"));
    EXPECT(send_simple_and_check(port,
        "GET /escape.txt HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "403 Forbidden"));
    EXPECT(send_simple_and_check(port,
        "PUT /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "405 Method Not Allowed"));
    EXPECT(send_simple_and_check(port,
        "PUT /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "Allow: GET, HEAD, POST"));
    EXPECT(send_simple_and_check(port,
        "FOOBAR /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        "501 Not Implemented"));
    EXPECT(send_simple_and_check(port,
        "GET /health HTTP/1.1\r\nConnection: close\r\n\r\n",
        "400 Bad Request"));

    // 3. HTTP/1.0 response version matches request version.
    printf("[TEST] http10_version_and_keepalive\n");
    EXPECT(send_simple_and_check(port,
        "GET /health HTTP/1.0\r\n\r\n",
        "HTTP/1.0 200 OK\r\n"));

    // Keep-alive: 2 sequential requests on one connection.
    {
        auto fd = connect_loopback(port, 0);
        EXPECT(fd >= 0);
        if (fd >= 0)
        {
            const char* r1 = "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
            const char* r2 = "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            craft_buf_t rx = {};
            EXPECT(buf_init(&rx, 4'096));
            EXPECT(send_all(fd, r1, strlen(r1)));
            size_t t1 = 0;
            EXPECT(recv_one_http_response(fd, &rx, &t1));
            buf_consume(&rx, t1);
            EXPECT(send_all(fd, r2, strlen(r2)));
            EXPECT(recv_until_eof(fd, &rx));
            EXPECT(buf_append(&rx, "", 1));
            EXPECT(strstr((const char*)buf_peek(&rx), "{\"status\":\"ok\"}\n") != nullptr);
            buf_free(&rx);
            close(fd);
        }
    }

    // 4. Pipelined GET /big.bin + GET /health followed immediately by SHUT_WR.
    printf("[TEST] pipelined_sendfile_with_shut_wr\n");
    {
        auto fd = connect_loopback(port, 16'384);
        EXPECT(fd >= 0);
        if (fd >= 0)
        {
            const char* pipe_req =
                "GET /big.bin HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
            EXPECT(send_all(fd, pipe_req, strlen(pipe_req)));
            EXPECT(shutdown(fd, SHUT_WR) == 0);

            craft_buf_t rx = {};
            EXPECT(buf_init(&rx, BIG_FILE_SIZE + 4'096));
            EXPECT(recv_until_eof(fd, &rx));

            auto base = buf_peek(&rx);
            auto total = buf_readable(&rx);
            // First response headers end at first "\r\n\r\n".
            size_t hdr1_end = 0;
            for (size_t i = 0; i + 3 < total; ++i)
            {
                if (base[i] == '\r' && base[i + 1] == '\n' &&
                    base[i + 2] == '\r' && base[i + 3] == '\n')
                {
                    hdr1_end = i + 4;
                    break;
                }
            }
            EXPECT(hdr1_end > 0);
            EXPECT(total > hdr1_end + BIG_FILE_SIZE);
            if (hdr1_end > 0 && total > hdr1_end + BIG_FILE_SIZE)
            {
                bool payload_ok = true;
                for (size_t i = 0; i < BIG_FILE_SIZE; ++i)
                {
                    if (base[hdr1_end + i] != (uint8_t)(i & 0x7Fu))
                    {
                        payload_ok = false;
                        break;
                    }
                }
                EXPECT(payload_ok);

                EXPECT(buf_append(&rx, "", 1));
                auto tail = (const char*)(buf_peek(&rx) + hdr1_end + BIG_FILE_SIZE);
                EXPECT(strstr(tail, "HTTP/1.1 200 OK") != nullptr);
                EXPECT(strstr(tail, "{\"status\":\"ok\"}\n") != nullptr);
            }
            buf_free(&rx);
            close(fd);
        }
    }

    // 5. Mid-transfer file truncation closes the connection instead of desyncing keep-alive.
    printf("[TEST] mid_transfer_truncation_closes_conn\n");
    {
        auto fd = connect_loopback(port, 4'096);
        EXPECT(fd >= 0);
        if (fd >= 0)
        {
            const char* req =
                "GET /trunc.bin HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
            EXPECT(send_all(fd, req, strlen(req)));

            // Read only response headers so sendfile() is still paused in progress.
            craft_buf_t rx = {};
            EXPECT(buf_init(&rx, 65'536));
            uint8_t one[1024];
            auto first_n = recv(fd, one, sizeof(one), 0);
            EXPECT(first_n > 0);
            if (first_n > 0)
            {
                EXPECT(buf_append(&rx, one, (size_t)first_n));
            }

            EXPECT(truncate(trunc_path, 4'096) == 0);
            EXPECT(recv_until_eof(fd, &rx));
            EXPECT(buf_readable(&rx) < TRUNC_FILE_SIZE);
            EXPECT(buf_append(&rx, "", 1));
            EXPECT(strstr((const char*)buf_peek(&rx), "{\"status\":\"ok\"}\n") == nullptr);

            buf_free(&rx);
            close(fd);
        }
    }

    // 6. Idle timerfd eviction closes inactive connection and increments timed_out_conns.
    printf("[TEST] idle_timeout_eviction\n");
    {
        auto fd = connect_loopback(port, 0);
        EXPECT(fd >= 0);
        if (fd >= 0)
        {
            uint8_t b = 0;
            auto n = recv(fd, &b, 1, 0);
            EXPECT(n == 0);
            close(fd);
        }
        auto stats = http_server_get_stats(srv);
        EXPECT(stats.timed_out_conns >= 1);
    }

    http_server_stop(srv);
    EXPECT(pthread_join(srv_tid, nullptr) == 0);
    EXPECT(targ.rc == 0);
    http_server_destroy(srv);

    (void)unlink(symlink_path);
    (void)unlink(secret_path);
    (void)unlink(trunc_path);
    (void)unlink(big_path);
    (void)unlink(space_path);
    (void)unlink(index_path);
    (void)rmdir(outside_dir);
    (void)rmdir(doc_root);

    if (g_failures == 0)
    {
        printf("\nALL HTTP SERVER TESTS PASSED!\n");
        return EXIT_SUCCESS;
    }
    fprintf(stderr, "\nHTTP SERVER TESTS FAILED: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
}
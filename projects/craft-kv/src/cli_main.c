#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kv_common.h"
#include "kv_resp.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

constexpr size_t KV_CLI_LINE_CAP = 8'192U;
constexpr size_t KV_CLI_READ_CHUNK = 8'192U;
constexpr size_t KV_CLI_BENCH_KEYSPACE = 10'000U;

static void print_usage(const char* prog)
{
    printf(
        "Usage: %s [options] [command [args...]]\n"
        "\n"
        "Options:\n"
        "  --host <host>      Server host (default: 127.0.0.1)\n"
        "  --port <port>      Server port (default: 6379)\n"
        "  --bench <N>        Run throughput benchmark (N SET + N GET operations)\n"
        "  --pipeline <P>     Batch size for --bench mode (default: 1)\n"
        "  -h, --help         Show this help message\n",
        prog
    );
}

[[nodiscard]] static bool parse_u64_positive(const char* s, uint64_t* out)
{
    if (s == nullptr || s[0] == '\0' || out == nullptr)
    {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    auto v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v == 0ULL)
    {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

[[nodiscard]] static int cli_connect(const char* host, uint16_t port)
{
    char port_str[16] = {};
    (void)snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || res == nullptr)
    {
        return -1;
    }

    int fd = -1;
    for (auto rp = res; rp != nullptr; rp = rp->ai_next)
    {
        fd = socket(rp->ai_family, rp->ai_socktype | SOCK_CLOEXEC, rp->ai_protocol);
        if (fd < 0)
        {
            continue;
        }
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0)
        {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

[[nodiscard]] static bool cli_write_all(int fd, const char* data, size_t len)
{
    size_t sent = 0U;
    while (sent < len)
    {
        auto n = write(fd, data + sent, len - sent);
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

[[nodiscard]] static bool cli_read_reply(int fd, kv_buf_t* rx_buf, kv_buf_t* pretty_out)
{
    char tmp[KV_CLI_READ_CHUNK] = {};
    for (;;)
    {
        if (rx_buf->len > 0U)
        {
            size_t consumed = 0U;
            auto st = kv_resp_format_reply(rx_buf->data, rx_buf->len, pretty_out, &consumed);
            if (st == KV_RESP_OK)
            {
                kv_buf_consume(rx_buf, consumed);
                return true;
            }
            if (st == KV_RESP_ERROR)
            {
                fprintf(stderr, "Error: malformed RESP2 response from server\n");
                return false;
            }
        }

        auto n = read(fd, tmp, sizeof(tmp));
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            perror("read");
            return false;
        }
        if (n == 0)
        {
            fprintf(stderr, "Error: server closed connection\n");
            return false;
        }
        if (kv_buf_append(rx_buf, tmp, (size_t)n) != KV_OK)
        {
            return false;
        }
    }
}

[[nodiscard]] static bool slice_eq_ci_cli(kv_slice_t s, const char* lit)
{
    auto n = strlen(lit);
    if (s.len != n)
    {
        return false;
    }
    for (size_t i = 0; i < n; ++i)
    {
        if (toupper((unsigned char)s.data[i]) != toupper((unsigned char)lit[i]))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] static int run_benchmark(
    int fd,
    uint64_t total_ops,
    size_t pipeline
)
{
    constexpr char PAYLOAD[] =
        "craft-kv-bench-payload-0123456789abcdef0123456789abcdef012345678";
    constexpr size_t PAYLOAD_LEN = sizeof(PAYLOAD) - 1U;

    kv_buf_t tx = {};
    kv_buf_t rx = {};
    kv_buf_t pretty = {};

    printf(
        "Running craft-kv benchmark: %" PRIu64 " SET + %" PRIu64 " GET (pipeline=%zu)...\n",
        total_ops,
        total_ops,
        pipeline
    );

    // Phase 1: SET benchmark
    auto set_start = kv_monotonic_ms();
    for (uint64_t i = 0; i < total_ops;)
    {
        kv_buf_clear(&tx);
        size_t batch = 0U;
        while (batch < pipeline && i + batch < total_ops)
        {
            char key_buf[32] = {};
            auto klen = snprintf(
                key_buf,
                sizeof(key_buf),
                "bench:k:%" PRIu64,
                (i + batch) % KV_CLI_BENCH_KEYSPACE
            );
            if (klen < 0 || (size_t)klen >= sizeof(key_buf))
            {
                kv_buf_free(&tx);
                kv_buf_free(&rx);
                kv_buf_free(&pretty);
                return EXIT_FAILURE;
            }
            kv_slice_t args[3] = {
                {.data = "SET", .len = 3U},
                {.data = key_buf, .len = (size_t)klen},
                {.data = PAYLOAD, .len = PAYLOAD_LEN},
            };
            if (kv_resp_encode_argv(&tx, args, 3U) != KV_OK)
            {
                kv_buf_free(&tx);
                kv_buf_free(&rx);
                kv_buf_free(&pretty);
                return EXIT_FAILURE;
            }
            batch++;
        }
        if (!cli_write_all(fd, tx.data, tx.len))
        {
            fprintf(stderr, "Error: write failed during SET benchmark\n");
            kv_buf_free(&tx);
            kv_buf_free(&rx);
            kv_buf_free(&pretty);
            return EXIT_FAILURE;
        }
        for (size_t b = 0; b < batch; ++b)
        {
            if (!cli_read_reply(fd, &rx, &pretty))
            {
                kv_buf_free(&tx);
                kv_buf_free(&rx);
                kv_buf_free(&pretty);
                return EXIT_FAILURE;
            }
        }
        i += batch;
    }
    auto set_elapsed_ms = kv_monotonic_ms() - set_start;
    if (set_elapsed_ms <= 0)
    {
        set_elapsed_ms = 1;
    }
    auto set_ops_sec = ((double)total_ops * 1'000.0) / (double)set_elapsed_ms;
    auto set_avg_us = ((double)set_elapsed_ms * 1'000.0) / (double)total_ops;
    printf(
        "  SET: %" PRIu64 " ops in %" PRId64 " ms | %.1f ops/sec | avg %.2f us/op\n",
        total_ops,
        set_elapsed_ms,
        set_ops_sec,
        set_avg_us
    );

    // Phase 2: GET benchmark
    auto get_start = kv_monotonic_ms();
    for (uint64_t i = 0; i < total_ops;)
    {
        kv_buf_clear(&tx);
        size_t batch = 0U;
        while (batch < pipeline && i + batch < total_ops)
        {
            char key_buf[32] = {};
            auto klen = snprintf(
                key_buf,
                sizeof(key_buf),
                "bench:k:%" PRIu64,
                (i + batch) % KV_CLI_BENCH_KEYSPACE
            );
            if (klen < 0 || (size_t)klen >= sizeof(key_buf))
            {
                kv_buf_free(&tx);
                kv_buf_free(&rx);
                kv_buf_free(&pretty);
                return EXIT_FAILURE;
            }
            kv_slice_t args[2] = {
                {.data = "GET", .len = 3U},
                {.data = key_buf, .len = (size_t)klen},
            };
            if (kv_resp_encode_argv(&tx, args, 2U) != KV_OK)
            {
                kv_buf_free(&tx);
                kv_buf_free(&rx);
                kv_buf_free(&pretty);
                return EXIT_FAILURE;
            }
            batch++;
        }
        if (!cli_write_all(fd, tx.data, tx.len))
        {
            fprintf(stderr, "Error: write failed during GET benchmark\n");
            kv_buf_free(&tx);
            kv_buf_free(&rx);
            kv_buf_free(&pretty);
            return EXIT_FAILURE;
        }
        for (size_t b = 0; b < batch; ++b)
        {
            if (!cli_read_reply(fd, &rx, &pretty))
            {
                kv_buf_free(&tx);
                kv_buf_free(&rx);
                kv_buf_free(&pretty);
                return EXIT_FAILURE;
            }
        }
        i += batch;
    }
    auto get_elapsed_ms = kv_monotonic_ms() - get_start;
    if (get_elapsed_ms <= 0)
    {
        get_elapsed_ms = 1;
    }
    auto get_ops_sec = ((double)total_ops * 1'000.0) / (double)get_elapsed_ms;
    auto get_avg_us = ((double)get_elapsed_ms * 1'000.0) / (double)total_ops;
    printf(
        "  GET: %" PRIu64 " ops in %" PRId64 " ms | %.1f ops/sec | avg %.2f us/op\n",
        total_ops,
        get_elapsed_ms,
        get_ops_sec,
        get_avg_us
    );

    kv_buf_free(&tx);
    kv_buf_free(&rx);
    kv_buf_free(&pretty);
    return EXIT_SUCCESS;
}

int main(int argc, char** argv)
{
    struct sigaction sa_ign = {};
    sa_ign.sa_handler = SIG_IGN;
    (void)sigaction(SIGPIPE, &sa_ign, nullptr);

    const char* host = "127.0.0.1";
    uint16_t port = KV_DEFAULT_PORT;
    uint64_t bench_ops = 0U;
    size_t pipeline = 1U;
    int cmd_start = argc;

    for (int i = 1; i < argc; ++i)
    {
        auto arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0)
        {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        }
        if (strcmp(arg, "--host") == 0 && i + 1 < argc)
        {
            host = argv[++i];
            continue;
        }
        if (strcmp(arg, "--port") == 0 && i + 1 < argc)
        {
            uint64_t p = 0U;
            if (!parse_u64_positive(argv[++i], &p) || p > 65'535U)
            {
                fprintf(stderr, "Error: invalid --port value\n");
                return EXIT_FAILURE;
            }
            port = (uint16_t)p;
            continue;
        }
        if (strcmp(arg, "--bench") == 0 && i + 1 < argc)
        {
            if (!parse_u64_positive(argv[++i], &bench_ops))
            {
                fprintf(stderr, "Error: invalid --bench count\n");
                return EXIT_FAILURE;
            }
            continue;
        }
        if (strcmp(arg, "--pipeline") == 0 && i + 1 < argc)
        {
            uint64_t p = 0U;
            if (!parse_u64_positive(argv[++i], &p) || p > 4'096U)
            {
                fprintf(stderr, "Error: invalid --pipeline size (1..4096)\n");
                return EXIT_FAILURE;
            }
            pipeline = (size_t)p;
            continue;
        }
        cmd_start = i;
        break;
    }

    auto fd = cli_connect(host, port);
    if (fd < 0)
    {
        fprintf(stderr, "Could not connect to craft-kv-server at %s:%u\n", host, (unsigned)port);
        return EXIT_FAILURE;
    }

    if (bench_ops > 0U)
    {
        auto rc = run_benchmark(fd, bench_ops, pipeline);
        close(fd);
        return rc;
    }

    kv_buf_t tx = {};
    kv_buf_t rx = {};
    kv_buf_t pretty = {};

    // One-shot command mode
    if (cmd_start < argc)
    {
        auto count = (size_t)(argc - cmd_start);
        kv_slice_t* slices = calloc(count, sizeof(kv_slice_t));
        if (slices == nullptr)
        {
            close(fd);
            return EXIT_FAILURE;
        }
        for (size_t i = 0; i < count; ++i)
        {
            auto s = argv[cmd_start + (int)i];
            slices[i] = (kv_slice_t)
            {
                .data = s, .len = strlen(s)
            };
        }

        int exit_code = EXIT_SUCCESS;
        if (kv_resp_encode_argv(&tx, slices, count) != KV_OK
            || !cli_write_all(fd, tx.data, tx.len)
            || !cli_read_reply(fd, &rx, &pretty))
        {
            exit_code = EXIT_FAILURE;
        }
        else
        {
            printf("%.*s\n", (int)pretty.len, pretty.data != nullptr ? pretty.data : "");
        }

        free(slices);
        kv_buf_free(&tx);
        kv_buf_free(&rx);
        kv_buf_free(&pretty);
        close(fd);
        return exit_code;
    }

    // Interactive REPL mode
    char line[KV_CLI_LINE_CAP] = {};
    kv_resp_cmd_t parsed = {};
    kv_resp_cmd_init(&parsed);

    for (;;)
    {
        printf("%s:%u> ", host, (unsigned)port);
        fflush(stdout);

        if (fgets(line, (int)sizeof(line), stdin) == nullptr)
        {
            printf("\n");
            break;
        }

        auto len = strlen(line);
        if (len == 0U)
        {
            continue;
        }
        if (line[len - 1U] != '\n')
        {
            if (len + 1U >= sizeof(line))
            {
                fprintf(stderr, "Error: input line too long\n");
                continue;
            }
            line[len++] = '\n';
            line[len] = '\0';
        }

        auto st = kv_resp_parse_command(line, len, &parsed);
        if (st != KV_RESP_OK)
        {
            fprintf(stderr, "Error: invalid command syntax (check quotes)\n");
            continue;
        }
        if (parsed.argc == 0U)
        {
            continue;
        }
        if (slice_eq_ci_cli(parsed.argv[0], "EXIT"))
        {
            break;
        }

        kv_buf_clear(&tx);
        if (kv_resp_encode_argv(&tx, parsed.argv, parsed.argc) != KV_OK)
        {
            fprintf(stderr, "Error: failed to encode RESP2 command\n");
            break;
        }
        if (!cli_write_all(fd, tx.data, tx.len))
        {
            fprintf(stderr, "Error: failed to send command to server\n");
            break;
        }
        if (!cli_read_reply(fd, &rx, &pretty))
        {
            break;
        }
        printf("%.*s\n", (int)pretty.len, pretty.data != nullptr ? pretty.data : "");

        if (slice_eq_ci_cli(parsed.argv[0], "QUIT"))
        {
            break;
        }
    }

    kv_resp_cmd_free(&parsed);
    kv_buf_free(&tx);
    kv_buf_free(&rx);
    kv_buf_free(&pretty);
    close(fd);
    return EXIT_SUCCESS;
}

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
constexpr size_t KV_CLI_MAX_RX_BUF = 67'108'864U;
constexpr size_t KV_CLI_MAX_HEADER_LINE = 64U;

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
    uint64_t acc = 0U;
    for (size_t i = 0; s[i] != '\0'; ++i)
    {
        if (s[i] < '0' || s[i] > '9')
        {
            return false;
        }
        auto d = (uint64_t)(s[i] - '0');
        if (acc > (UINT64_MAX - d) / 10U)
        {
            return false;
        }
        acc = acc * 10U + d;
    }
    if (acc == 0U)
    {
        return false;
    }
    *out = acc;
    return true;
}

[[nodiscard]] static bool parse_i64_cli(const char* s, size_t len, int64_t* out)
{
    if (s == nullptr || len == 0U || out == nullptr)
    {
        return false;
    }
    size_t i = 0U;
    bool neg = false;
    if (s[0] == '-')
    {
        neg = true;
        i = 1U;
    }
    if (i >= len)
    {
        return false;
    }
    uint64_t acc = 0U;
    uint64_t limit = neg ? ((uint64_t)INT64_MAX + 1U) : (uint64_t)INT64_MAX;
    for (; i < len; ++i)
    {
        if (s[i] < '0' || s[i] > '9')
        {
            return false;
        }
        auto d = (uint64_t)(s[i] - '0');
        if (acc > (limit - d) / 10U)
        {
            return false;
        }
        acc = acc * 10U + d;
    }
    if (neg)
    {
        *out = (acc == (uint64_t)INT64_MAX + 1U) ? INT64_MIN : -(int64_t)acc;
    }
    else
    {
        *out = (int64_t)acc;
    }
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

enum CliScanStatus : uint8_t
{
    CLI_SCAN_INCOMPLETE = 0,
    CLI_SCAN_READY,
    CLI_SCAN_ERROR,
};

typedef struct cli_rx_scanner
{
    size_t scan_pos;
    size_t expect_elems;
    size_t bulk_need;
} cli_rx_scanner_t;

// Scans newly arrived bytes once (O(N) total) to detect complete RESP2 frame boundaries
// without re-parsing large partial payloads on every read().
[[nodiscard]] static enum CliScanStatus cli_scan_frame(
    const char* data,
    size_t len,
    cli_rx_scanner_t* st
)
{
    while (st->scan_pos < len && st->expect_elems > 0U)
    {
        if (st->bulk_need > 0U)
        {
            auto avail = len - st->scan_pos;
            auto skip = avail < st->bulk_need ? avail : st->bulk_need;
            st->scan_pos += skip;
            st->bulk_need -= skip;
            if (st->bulk_need == 0U)
            {
                st->expect_elems--;
            }
            continue;
        }

        auto lead = data[st->scan_pos];
        size_t max_line = 0U;
        switch (lead)
        {
        case '+':
        case '-':
            max_line = KV_MAX_INLINE_LEN;
            break;
        case ':':
        case '$':
        case '*':
            max_line = KV_CLI_MAX_HEADER_LINE;
            break;
        default:
            return CLI_SCAN_ERROR;
        }

        auto avail = len - st->scan_pos;
        const char* nl = memchr(data + st->scan_pos + 1U, '\n', avail > 0U ? avail - 1U : 0U);
        if (nl == nullptr)
        {
            return avail > max_line ? CLI_SCAN_ERROR : CLI_SCAN_INCOMPLETE;
        }
        auto nl_pos = (size_t)(nl - data);
        if (nl_pos == st->scan_pos || data[nl_pos - 1U] != '\r')
        {
            return CLI_SCAN_ERROR;
        }
        auto payload_start = st->scan_pos + 1U;
        auto payload_len = (nl_pos - 1U) - payload_start;
        if (payload_len > max_line)
        {
            return CLI_SCAN_ERROR;
        }
        st->scan_pos = nl_pos + 1U;

        if (lead == '+' || lead == '-')
        {
            st->expect_elems--;
        }
        else if (lead == ':')
        {
            int64_t ival = 0;
            if (!parse_i64_cli(data + payload_start, payload_len, &ival))
            {
                return CLI_SCAN_ERROR;
            }
            st->expect_elems--;
        }
        else if (lead == '$')
        {
            int64_t blen = 0;
            if (!parse_i64_cli(data + payload_start, payload_len, &blen) || blen < -1
                || (blen >= 0 && (size_t)blen > KV_MAX_VAL_LEN))
            {
                return CLI_SCAN_ERROR;
            }
            if (blen == -1)
            {
                st->expect_elems--;
            }
            else
            {
                st->bulk_need = (size_t)blen + 2U;
            }
        }
        else
        {
            int64_t count = 0;
            if (!parse_i64_cli(data + payload_start, payload_len, &count) || count < -1)
            {
                return CLI_SCAN_ERROR;
            }
            if (count <= 0)
            {
                st->expect_elems--;
            }
            else
            {
                auto add = (size_t)count;
                if (add > SIZE_MAX - (st->expect_elems - 1U))
                {
                    return CLI_SCAN_ERROR;
                }
                st->expect_elems = (st->expect_elems - 1U) + add;
            }
        }
    }

    return st->expect_elems == 0U ? CLI_SCAN_READY : CLI_SCAN_INCOMPLETE;
}

[[nodiscard]] static bool cli_read_reply(
    int fd,
    kv_buf_t* rx_buf,
    kv_buf_t* pretty_out,
    bool* out_is_err
)
{
    if (out_is_err != nullptr)
    {
        *out_is_err = false;
    }
    cli_rx_scanner_t scanner = {
        .scan_pos = 0U,
        .expect_elems = 1U,
        .bulk_need = 0U,
    };
    char tmp[KV_CLI_READ_CHUNK] = {};
    for (;;)
    {
        auto cur_len = kv_buf_len(rx_buf);
        if (cur_len > 0U)
        {
            auto data = kv_buf_data(rx_buf);
            auto scan_st = cli_scan_frame(data, cur_len, &scanner);
            if (scan_st == CLI_SCAN_READY)
            {
                size_t consumed = 0U;
                bool is_err = (data[0] == '-');
                auto st = kv_resp_format_reply(data, cur_len, pretty_out, &consumed);
                if (st == KV_RESP_OK)
                {
                    if (out_is_err != nullptr)
                    {
                        *out_is_err = is_err;
                    }
                    kv_buf_consume(rx_buf, consumed);
                    return true;
                }
                fprintf(stderr, "Error: malformed RESP2 response from server\n");
                return false;
            }
            if (scan_st == CLI_SCAN_ERROR)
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
        if (cur_len > KV_CLI_MAX_RX_BUF || (size_t)n > KV_CLI_MAX_RX_BUF - cur_len)
        {
            fprintf(stderr, "Error: response exceeds 64 MiB limit\n");
            return false;
        }
        if (kv_buf_append(rx_buf, tmp, (size_t)n) != KV_OK)
        {
            return false;
        }
    }
}

static void print_reply_escaped(const kv_buf_t* pretty)
{
    auto data = (const unsigned char*)kv_buf_data(pretty);
    auto len = kv_buf_len(pretty);
    for (size_t i = 0; i < len; ++i)
    {
        auto ch = data[i];
        if (ch == '\n' || ch == '\r' || ch == '\t' || (ch >= 0x20U && ch != 0x7FU))
        {
            (void)putchar((int)ch);
        }
        else
        {
            (void)printf("\\x%02x", (unsigned)ch);
        }
    }
    (void)putchar('\n');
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

    uint64_t set_errors = 0U;
    uint64_t get_errors = 0U;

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
        if (!cli_write_all(fd, kv_buf_data(&tx), kv_buf_len(&tx)))
        {
            fprintf(stderr, "Error: write failed during SET benchmark\n");
            kv_buf_free(&tx);
            kv_buf_free(&rx);
            kv_buf_free(&pretty);
            return EXIT_FAILURE;
        }
        for (size_t b = 0; b < batch; ++b)
        {
            bool is_err = false;
            if (!cli_read_reply(fd, &rx, &pretty, &is_err))
            {
                kv_buf_free(&tx);
                kv_buf_free(&rx);
                kv_buf_free(&pretty);
                return EXIT_FAILURE;
            }
            if (is_err)
            {
                if (set_errors == 0U)
                {
                    fprintf(stderr, "Error: server replied during SET: ");
                    fprintf(stderr, "%.*s\n", (int)kv_buf_len(&pretty), kv_buf_data(&pretty));
                }
                set_errors++;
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
        "  SET: %" PRIu64 " ops in %" PRId64 " ms | %.1f ops/sec | avg %.2f us/op | errors=%"
        PRIu64 "\n",
        total_ops,
        set_elapsed_ms,
        set_ops_sec,
        set_avg_us,
        set_errors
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
        if (!cli_write_all(fd, kv_buf_data(&tx), kv_buf_len(&tx)))
        {
            fprintf(stderr, "Error: write failed during GET benchmark\n");
            kv_buf_free(&tx);
            kv_buf_free(&rx);
            kv_buf_free(&pretty);
            return EXIT_FAILURE;
        }
        for (size_t b = 0; b < batch; ++b)
        {
            bool is_err = false;
            if (!cli_read_reply(fd, &rx, &pretty, &is_err))
            {
                kv_buf_free(&tx);
                kv_buf_free(&rx);
                kv_buf_free(&pretty);
                return EXIT_FAILURE;
            }
            if (is_err)
            {
                if (get_errors == 0U)
                {
                    fprintf(stderr, "Error: server replied during GET: ");
                    fprintf(stderr, "%.*s\n", (int)kv_buf_len(&pretty), kv_buf_data(&pretty));
                }
                get_errors++;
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
        "  GET: %" PRIu64 " ops in %" PRId64 " ms | %.1f ops/sec | avg %.2f us/op | errors=%"
        PRIu64 "\n",
        total_ops,
        get_elapsed_ms,
        get_ops_sec,
        get_avg_us,
        get_errors
    );

    kv_buf_free(&tx);
    kv_buf_free(&rx);
    kv_buf_free(&pretty);
    return (set_errors == 0U && get_errors == 0U) ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char** argv)
{
    struct sigaction sa_ign = {};
    sa_ign.sa_handler = SIG_IGN;
    (void)sigemptyset(&sa_ign.sa_mask);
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
        if (strcmp(arg, "--host") == 0)
        {
            if (i + 1 >= argc)
            {
                fprintf(stderr, "Error: missing value for --host\n");
                return EXIT_FAILURE;
            }
            host = argv[++i];
            continue;
        }
        if (strcmp(arg, "--port") == 0)
        {
            if (i + 1 >= argc)
            {
                fprintf(stderr, "Error: missing value for --port\n");
                return EXIT_FAILURE;
            }
            uint64_t p = 0U;
            if (!parse_u64_positive(argv[++i], &p) || p > 65'535U)
            {
                fprintf(stderr, "Error: invalid --port value\n");
                return EXIT_FAILURE;
            }
            port = (uint16_t)p;
            continue;
        }
        if (strcmp(arg, "--bench") == 0)
        {
            if (i + 1 >= argc)
            {
                fprintf(stderr, "Error: missing value for --bench\n");
                return EXIT_FAILURE;
            }
            if (!parse_u64_positive(argv[++i], &bench_ops))
            {
                fprintf(stderr, "Error: invalid --bench count\n");
                return EXIT_FAILURE;
            }
            continue;
        }
        if (strcmp(arg, "--pipeline") == 0)
        {
            if (i + 1 >= argc)
            {
                fprintf(stderr, "Error: missing value for --pipeline\n");
                return EXIT_FAILURE;
            }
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
            || !cli_write_all(fd, kv_buf_data(&tx), kv_buf_len(&tx))
            || !cli_read_reply(fd, &rx, &pretty, nullptr))
        {
            exit_code = EXIT_FAILURE;
        }
        else
        {
            print_reply_escaped(&pretty);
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
                int ch = 0;
                while ((ch = fgetc(stdin)) != EOF && ch != '\n')
                {
                }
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
        if (!cli_write_all(fd, kv_buf_data(&tx), kv_buf_len(&tx)))
        {
            fprintf(stderr, "Error: failed to send command to server\n");
            break;
        }
        if (!cli_read_reply(fd, &rx, &pretty, nullptr))
        {
            break;
        }
        print_reply_escaped(&pretty);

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
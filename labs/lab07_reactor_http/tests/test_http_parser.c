#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "buffer.h"
#include "http_parser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void test_buf_growth_and_compaction()
{
    printf("[TEST] test_buf_growth_and_compaction\n");

    craft_buf_t buf = {};
    EXPECT(buf_init(&buf, 64));
    EXPECT(buf.capacity == 64);
    EXPECT(buf_readable(&buf) == 0);
    EXPECT(buf_writable(&buf) == 64);

    EXPECT(buf_append_str(&buf, "HTTP/1.1 "));
    EXPECT(buf_append_fmt(&buf, "%d %s\r\n", 200, "OK"));
    EXPECT(buf_readable(&buf) == 17);
    EXPECT(memcmp(buf_peek(&buf), "HTTP/1.1 200 OK\r\n", 17) == 0);

    // Trigger compaction without reallocation: repeatedly write 24 bytes and consume 24 bytes.
    static const char CHUNK[25] = "0123456789abcdef01234567";
    buf_clear(&buf);
    for (int i = 0; i < 100; ++i)
    {
        EXPECT(buf_append(&buf, CHUNK, 24));
        EXPECT(buf_readable(&buf) == 24);
        buf_consume(&buf, 20);
        EXPECT(buf_readable(&buf) == 4);
        EXPECT(memcmp(buf_peek(&buf), "4567", 4) == 0);
        buf_consume(&buf, 4);
        EXPECT(buf_readable(&buf) == 0);
    }
    EXPECT(buf.capacity == 64);

    // Partial consume staying non-empty should compact when read_pos reaches capacity / 2.
    EXPECT(buf_append(&buf, CHUNK, 24));
    EXPECT(buf_append(&buf, CHUNK, 24));
    buf_consume(&buf, 40);
    EXPECT(buf_readable(&buf) == 8);
    EXPECT(buf.read_pos == 0);
    EXPECT(memcmp(buf_peek(&buf), "01234567", 8) == 0);

    // Trigger dynamic growth past 64 bytes.
    char large[300];
    memset(large, 'A', sizeof(large));
    EXPECT(buf_append(&buf, large, sizeof(large)));
    EXPECT(buf_readable(&buf) == 308);
    EXPECT(buf.capacity >= 308);
    EXPECT(memcmp(buf_peek(&buf), "01234567", 8) == 0);
    EXPECT(buf_peek(&buf)[8] == 'A');
    EXPECT(buf_peek(&buf)[307] == 'A');

    buf_consume(&buf, 1'000);
    EXPECT(buf_readable(&buf) == 0);
    buf_free(&buf);
    EXPECT(buf.data == nullptr);
}

static void test_parse_get_with_query_and_headers()
{
    printf("[TEST] test_parse_get_with_query_and_headers\n");

    static const char RAW[] =
        "GET /echo?lang=c23&mode=epoll HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "User-Agent: craft-test/1.0\r\n"
        "X-Custom-Header:   trimmed value  \t\r\n"
        "\r\n";

    http_parser_t parser = {};
    http_request_t req = {};
    http_parser_init(&parser);
    http_request_init(&req);

    size_t consumed = 0;
    auto res = http_parse_request(&parser, &req,
                                  (const uint8_t*)RAW, sizeof(RAW) - 1, &consumed);
    EXPECT(res == HTTP_PARSE_OK);
    EXPECT(consumed == sizeof(RAW) - 1);
    EXPECT(req.method == HTTP_METHOD_GET);
    EXPECT(strcmp(http_method_str(req.method), "GET") == 0);
    EXPECT(strcmp(req.path, "/echo") == 0);
    EXPECT(strcmp(req.query, "lang=c23&mode=epoll") == 0);
    EXPECT(strcmp(req.version, "HTTP/1.1") == 0);
    EXPECT(req.keep_alive == true);
    EXPECT(req.header_count == 3);

    auto host = http_request_get_header(&req, "host");
    EXPECT(host != nullptr && strcmp(host, "localhost:8080") == 0);
    auto custom = http_request_get_header(&req, "X-CUSTOM-HEADER");
    EXPECT(custom != nullptr && strcmp(custom, "trimmed value") == 0);
    EXPECT(http_request_get_header(&req, "X-Missing") == nullptr);

    http_request_reset(&req);
}

static void test_parse_byte_by_byte_fragmented()
{
    printf("[TEST] test_parse_byte_by_byte_fragmented\n");

    static const char RAW[] =
        "POST /echo?src=stream HTTP/1.1\r\n"
        "Host: example.local\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 19\r\n"
        "Connection: keep-alive\r\n"
        "\r\n"
        "hello reactor world";

    constexpr size_t TOTAL_LEN = sizeof(RAW) - 1;

    craft_buf_t rx = {};
    EXPECT(buf_init(&rx, 16));

    http_parser_t parser = {};
    http_request_t req = {};
    http_parser_init(&parser);
    http_request_init(&req);

    enum HttpParseResult final_res = HTTP_PARSE_INCOMPLETE;
    for (size_t i = 0; i < TOTAL_LEN; ++i)
    {
        EXPECT(buf_append(&rx, &RAW[i], 1));
        size_t consumed = 0;
        final_res = http_parse_request(&parser, &req,
                                       buf_peek(&rx), buf_readable(&rx), &consumed);
        buf_consume(&rx, consumed);
        if (i + 1 < TOTAL_LEN)
        {
            EXPECT(final_res == HTTP_PARSE_INCOMPLETE);
        }
    }

    EXPECT(final_res == HTTP_PARSE_OK);
    EXPECT(buf_readable(&rx) == 0);
    EXPECT(req.method == HTTP_METHOD_POST);
    EXPECT(strcmp(req.path, "/echo") == 0);
    EXPECT(strcmp(req.query, "src=stream") == 0);
    EXPECT(req.keep_alive == true);
    EXPECT(req.has_content_length == true);
    EXPECT(req.content_length == 19);
    EXPECT(req.body_len == 19);
    EXPECT(req.body != nullptr && memcmp(req.body, "hello reactor world", 19) == 0);

    http_request_reset(&req);
    buf_free(&rx);
}

static void test_parse_keepalive_pipelining()
{
    printf("[TEST] test_parse_keepalive_pipelining\n");

    static const char PIPELINE[] =
        "GET /health HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "\r\n"
        "POST /echo HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 5\r\n"
        "Connection: close\r\n"
        "\r\n"
        "12345"
        "HEAD /stats HTTP/1.0\r\n"
        "\r\n";

    craft_buf_t rx = {};
    EXPECT(buf_init(&rx, 128));
    EXPECT(buf_append(&rx, PIPELINE, sizeof(PIPELINE) - 1));

    http_parser_t parser = {};
    http_request_t req = {};

    // Request 1: GET /health (HTTP/1.1 default keep-alive)
    http_parser_init(&parser);
    http_request_init(&req);
    size_t consumed = 0;
    auto res1 = http_parse_request(&parser, &req, buf_peek(&rx), buf_readable(&rx), &consumed);
    buf_consume(&rx, consumed);
    EXPECT(res1 == HTTP_PARSE_OK);
    EXPECT(req.method == HTTP_METHOD_GET);
    EXPECT(strcmp(req.path, "/health") == 0);
    EXPECT(req.keep_alive == true);
    http_request_reset(&req);

    // Request 2: POST /echo with 5-byte body and Connection: close
    http_parser_init(&parser);
    auto res2 = http_parse_request(&parser, &req, buf_peek(&rx), buf_readable(&rx), &consumed);
    buf_consume(&rx, consumed);
    EXPECT(res2 == HTTP_PARSE_OK);
    EXPECT(req.method == HTTP_METHOD_POST);
    EXPECT(strcmp(req.path, "/echo") == 0);
    EXPECT(req.body_len == 5);
    EXPECT(req.body != nullptr && memcmp(req.body, "12345", 5) == 0);
    EXPECT(req.keep_alive == false);
    http_request_reset(&req);

    // Request 3: HEAD /stats (HTTP/1.0 default close)
    http_parser_init(&parser);
    auto res3 = http_parse_request(&parser, &req, buf_peek(&rx), buf_readable(&rx), &consumed);
    buf_consume(&rx, consumed);
    EXPECT(res3 == HTTP_PARSE_OK);
    EXPECT(req.method == HTTP_METHOD_HEAD);
    EXPECT(strcmp(req.path, "/stats") == 0);
    EXPECT(strcmp(req.version, "HTTP/1.0") == 0);
    EXPECT(req.keep_alive == false);
    EXPECT(buf_readable(&rx) == 0);

    http_request_reset(&req);
    buf_free(&rx);
}

static void test_parse_post_chunked_boundaries()
{
    printf("[TEST] test_parse_post_chunked_boundaries\n");

    static const char* CHUNKS[] = {
        "POST /ec",
        "ho HTTP/1.1\r",
        "\nHost: local",
        "\r\nContent-Len",
        "gth: 10\r\n\r",
        "\nabcd",
        "ef",
        "ghij",
    };

    craft_buf_t rx = {};
    EXPECT(buf_init(&rx, 32));
    http_parser_t parser = {};
    http_request_t req = {};
    http_parser_init(&parser);
    http_request_init(&req);

    enum HttpParseResult res = HTTP_PARSE_INCOMPLETE;
    constexpr size_t NUM_CHUNKS = sizeof(CHUNKS) / sizeof(CHUNKS[0]);
    for (size_t i = 0; i < NUM_CHUNKS; ++i)
    {
        EXPECT(buf_append_str(&rx, CHUNKS[i]));
        size_t consumed = 0;
        res = http_parse_request(&parser, &req, buf_peek(&rx), buf_readable(&rx), &consumed);
        buf_consume(&rx, consumed);
        if (i + 1 < NUM_CHUNKS)
        {
            EXPECT(res == HTTP_PARSE_INCOMPLETE);
        }
    }

    EXPECT(res == HTTP_PARSE_OK);
    EXPECT(req.body_len == 10);
    EXPECT(req.body != nullptr && strcmp((const char *)req.body, "abcdefghij") == 0);

    http_request_reset(&req);
    buf_free(&rx);
}

static void test_parse_malformed_requests()
{
    printf("[TEST] test_parse_malformed_requests\n");

    static const char* BAD_CASES[] = {
        "INVALID / HTTP/1.1\r\nHost: localhost\r\n\r\n",
        "GET / HTTP/2.0\r\nHost: localhost\r\n\r\n",
        "GET  / HTTP/1.1\r\nHost: localhost\r\n\r\n",
        "GET relative/path HTTP/1.1\r\nHost: localhost\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: localhost\r\nBadHeaderNoColon\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: localhost\r\nBad Name: val\r\n\r\n",
        "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: -5\r\n\r\n",
        "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 12abc\r\n\r\n",
        "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nContent-Length: 9\r\n\r\nhello",
        "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 999999999999\r\n\r\n",
        // Missing, empty, or duplicate Host header
        "GET / HTTP/1.1\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: \r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a.local\r\nHost: b.local\r\n\r\n",
        "GET / HTTP/1.0\r\nHost: a.local\r\nHost: a.local\r\n\r\n",
        // Host header containing whitespace
        "GET / HTTP/1.1\r\nHost: a b\r\n\r\n",
        // Fragment in request target
        "GET /index.html#section HTTP/1.1\r\nHost: localhost\r\n\r\n",
        "GET /echo?a=1#frag HTTP/1.1\r\nHost: localhost\r\n\r\n",
        // Unexpected body on GET / HEAD
        "GET /health HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nhello",
        "HEAD /health HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\n\r\nx",
        // Bare CR / bare LF
        "GET / HTTP/1.1\nHost: localhost\r\n\r\n",
        "GET / HTTP/1.1\rHost: localhost\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: localhost\n\r\n",
        "GET / HTTP/1.1\r\nHost: local\rhost\r\n\r\n",
        "GET / HTTP/1.1\n",
        "GET / HTTP/1.1\rX",
    };

    constexpr size_t NUM_BAD = sizeof(BAD_CASES) / sizeof(BAD_CASES[0]);
    for (size_t i = 0; i < NUM_BAD; ++i)
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);

        size_t consumed = 0;
        auto res = http_parse_request(&parser, &req,
                                      (const uint8_t*)BAD_CASES[i],
                                      strlen(BAD_CASES[i]),
                                      &consumed);
        EXPECT(res == HTTP_PARSE_ERROR);
        http_request_reset(&req);
    }
}

static void test_host_and_sticky_connection_and_methods()
{
    printf("[TEST] test_host_and_sticky_connection_and_methods\n");

    // HTTP/1.0 may omit Host and GET with Content-Length: 0 is allowed.
    static const char HTTP10_NO_HOST[] =
        "GET /health HTTP/1.0\r\n"
        "Content-Length: 0\r\n"
        "\r\n";
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);
        size_t consumed = 0;
        auto res = http_parse_request(&parser, &req,
                                      (const uint8_t*)HTTP10_NO_HOST,
                                      sizeof(HTTP10_NO_HOST) - 1, &consumed);
        EXPECT(res == HTTP_PARSE_OK);
        EXPECT(strcmp(req.version, "HTTP/1.0") == 0);
        EXPECT(req.keep_alive == false);
        http_request_reset(&req);
    }

    // Sticky Connection: close cannot be overridden by a later Connection: keep-alive.
    static const char STICKY_CLOSE_1[] =
        "GET /health HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: close\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";
    static const char STICKY_CLOSE_2[] =
        "GET /health HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: keep-alive, close\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";
    static const char STICKY_CLOSE_3[] =
        "GET /health HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: keep-alive\r\n"
        "Connection: close\r\n"
        "\r\n";
    const char* sticky_cases[] = {STICKY_CLOSE_1, STICKY_CLOSE_2, STICKY_CLOSE_3};
    for (size_t i = 0; i < sizeof(sticky_cases) / sizeof(sticky_cases[0]); ++i)
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);
        size_t consumed = 0;
        auto res = http_parse_request(&parser, &req,
                                      (const uint8_t*)sticky_cases[i],
                                      strlen(sticky_cases[i]), &consumed);
        EXPECT(res == HTTP_PARSE_OK);
        EXPECT(req.keep_alive == false);
        http_request_reset(&req);
    }

    // Known unsupported methods -> 405 Method Not Allowed; unknown token -> 501 Not Implemented.
    static const char* M405[] = {
        "PUT /item HTTP/1.1\r\nHost: localhost\r\n\r\n",
        "DELETE /item HTTP/1.1\r\nHost: localhost\r\n\r\n",
        "OPTIONS / HTTP/1.1\r\nHost: localhost\r\n\r\n",
    };
    for (size_t i = 0; i < sizeof(M405) / sizeof(M405[0]); ++i)
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);
        size_t consumed = 0;
        auto res = http_parse_request(&parser, &req,
                                      (const uint8_t*)M405[i], strlen(M405[i]), &consumed);
        EXPECT(res == HTTP_PARSE_ERROR);
        EXPECT(parser.error_status == 405);
        http_request_reset(&req);
    }

    static const char M501[] = "FOOBAR / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);
        size_t consumed = 0;
        auto res = http_parse_request(&parser, &req,
                                      (const uint8_t*)M501, sizeof(M501) - 1, &consumed);
        EXPECT(res == HTTP_PARSE_ERROR);
        EXPECT(parser.error_status == 501);
        http_request_reset(&req);
    }
}

static void test_limits()
{
    printf("[TEST] test_limits\n");

    // Buffer max cap rejection.
    craft_buf_t buf = {};
    EXPECT(!buf_init(&buf, CRAFT_BUF_MAX_CAP + 1));
    EXPECT(buf_init(&buf, 64));
    uint8_t dummy = 'X';
    EXPECT(!buf_append(&buf, &dummy, CRAFT_BUF_MAX_CAP + 1));
    buf_free(&buf);

    // Too many headers (> HTTP_MAX_HEADERS).
    craft_buf_t req_buf = {};
    EXPECT(buf_init(&req_buf, 1024));
    EXPECT(buf_append_str(&req_buf, "GET / HTTP/1.1\r\nHost: localhost\r\n"));
    for (size_t i = 0; i < HTTP_MAX_HEADERS; ++i)
    {
        EXPECT(buf_append_fmt(&req_buf, "X-H%zu: v\r\n", i));
    }
    EXPECT(buf_append_str(&req_buf, "\r\n"));
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);
        size_t consumed = 0;
        auto res = http_parse_request(&parser, &req,
                                      buf_peek(&req_buf), buf_readable(&req_buf), &consumed);
        EXPECT(res == HTTP_PARSE_ERROR);
        EXPECT(parser.error_status == 400);
        http_request_reset(&req);
    }

    // Header name length limit (>= HTTP_MAX_HEADER_NAME_LEN).
    buf_clear(&req_buf);
    EXPECT(buf_append_str(&req_buf, "GET / HTTP/1.1\r\nHost: localhost\r\n"));
    for (size_t i = 0; i < HTTP_MAX_HEADER_NAME_LEN; ++i)
    {
        EXPECT(buf_append(&req_buf, "A", 1));
    }
    EXPECT(buf_append_str(&req_buf, ": val\r\n\r\n"));
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);
        size_t consumed = 0;
        EXPECT(http_parse_request(&parser, &req, buf_peek(&req_buf), buf_readable(&req_buf),
            &consumed) == HTTP_PARSE_ERROR);
        http_request_reset(&req);
    }

    // Header value length limit (>= HTTP_MAX_HEADER_VAL_LEN).
    buf_clear(&req_buf);
    EXPECT(buf_append_str(&req_buf, "GET / HTTP/1.1\r\nHost: localhost\r\nX-Big: "));
    for (size_t i = 0; i < HTTP_MAX_HEADER_VAL_LEN; ++i)
    {
        EXPECT(buf_append(&req_buf, "B", 1));
    }
    EXPECT(buf_append_str(&req_buf, "\r\n\r\n"));
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);
        size_t consumed = 0;
        EXPECT(http_parse_request(&parser, &req, buf_peek(&req_buf), buf_readable(&req_buf),
            &consumed) == HTTP_PARSE_ERROR);
        http_request_reset(&req);
    }

    // Total header bytes limit (> HTTP_MAX_HEADER_BYTES).
    buf_clear(&req_buf);
    EXPECT(buf_append_str(&req_buf, "GET / HTTP/1.1\r\nHost: localhost\r\n"));
    for (size_t i = 0; i < HTTP_MAX_HEADER_BYTES; ++i)
    {
        EXPECT(buf_append(&req_buf, "C", 1));
    }
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);
        size_t consumed = 0;
        EXPECT(http_parse_request(&parser, &req, buf_peek(&req_buf), buf_readable(&req_buf),
            &consumed) == HTTP_PARSE_ERROR);
        http_request_reset(&req);
    }

    // Body max limit (HTTP_MAX_BODY_BYTES + 1).
    buf_clear(&req_buf);
    EXPECT(buf_append_fmt(&req_buf,
        "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: %zu\r\n\r\n",
        HTTP_MAX_BODY_BYTES + 1));
    {
        http_parser_t parser = {};
        http_request_t req = {};
        http_parser_init(&parser);
        http_request_init(&req);
        size_t consumed = 0;
        EXPECT(http_parse_request(&parser, &req, buf_peek(&req_buf), buf_readable(&req_buf),
            &consumed) == HTTP_PARSE_ERROR);
        http_request_reset(&req);
    }

    buf_free(&req_buf);
}

static void test_path_traversal_rejection()
{
    printf("[TEST] test_path_traversal_rejection\n");

    // Safe paths
    EXPECT(http_path_is_safe("/"));
    EXPECT(http_path_is_safe("/index.html"));
    EXPECT(http_path_is_safe("/assets/css/main.css"));
    EXPECT(http_path_is_safe("/docs/v1.0/file..notes.txt"));

    // Unsafe traversal and injection paths
    EXPECT(!http_path_is_safe(nullptr));
    EXPECT(!http_path_is_safe(""));
    EXPECT(!http_path_is_safe("etc/passwd"));
    EXPECT(!http_path_is_safe("/../etc/passwd"));
    EXPECT(!http_path_is_safe("/static/../../etc/shadow"));
    EXPECT(!http_path_is_safe("/static/.."));
    EXPECT(!http_path_is_safe("/%2e%2e/etc/passwd"));
    EXPECT(!http_path_is_safe("/%2E./secret"));
    EXPECT(!http_path_is_safe("/a%2f..%2fb"));
    EXPECT(!http_path_is_safe("/a%2fb"));
    EXPECT(!http_path_is_safe("/a%5cb"));
    EXPECT(!http_path_is_safe("/dir\\file.txt"));
    EXPECT(!http_path_is_safe("/index.html%00.png"));
    EXPECT(!http_path_is_safe("/bad%2"));
    EXPECT(http_path_is_safe("/hello%20world.txt"));

    static const char TRAVERSAL_REQ[] =
        "GET /static/../../etc/passwd HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "\r\n";

    http_parser_t parser = {};
    http_request_t req = {};
    http_parser_init(&parser);
    http_request_init(&req);

    size_t consumed = 0;
    auto res = http_parse_request(&parser, &req,
                                  (const uint8_t*)TRAVERSAL_REQ,
                                  sizeof(TRAVERSAL_REQ) - 1,
                                  &consumed);
    EXPECT(res == HTTP_PARSE_ERROR);
    http_request_reset(&req);
}

int main()
{
    test_buf_growth_and_compaction();
    test_parse_get_with_query_and_headers();
    test_parse_byte_by_byte_fragmented();
    test_parse_keepalive_pipelining();
    test_parse_post_chunked_boundaries();
    test_parse_malformed_requests();
    test_host_and_sticky_connection_and_methods();
    test_limits();
    test_path_traversal_rejection();

    if (g_failures == 0)
    {
        printf("\nALL TESTS PASSED!\n");
        return EXIT_SUCCESS;
    }
    fprintf(stderr, "\nTESTS FAILED: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
}
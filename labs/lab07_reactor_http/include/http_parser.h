#ifndef CRAFT_REACTOR_HTTP_PARSER_H
#define CRAFT_REACTOR_HTTP_PARSER_H

#include <stddef.h>
#include <stdint.h>

static constexpr size_t HTTP_MAX_PATH_LEN = 1'024;
static constexpr size_t HTTP_MAX_QUERY_LEN = 1'024;
static constexpr size_t HTTP_MAX_VERSION_LEN = 16;
static constexpr size_t HTTP_MAX_HEADERS = 32;
static constexpr size_t HTTP_MAX_HEADER_NAME_LEN = 64;
static constexpr size_t HTTP_MAX_HEADER_VAL_LEN = 512;
static constexpr size_t HTTP_MAX_HEADER_BYTES = 16'384;
static constexpr size_t HTTP_MAX_BODY_BYTES = 4'194'304;

enum HttpMethod : uint8_t
{
    HTTP_METHOD_UNKNOWN = 0,
    HTTP_METHOD_GET,
    HTTP_METHOD_HEAD,
    HTTP_METHOD_POST,
};

enum HttpParseResult : uint8_t
{
    HTTP_PARSE_INCOMPLETE = 0,
    HTTP_PARSE_OK,
    HTTP_PARSE_ERROR,
};

enum HttpParseState : uint8_t
{
    HTTP_STATE_REQUEST_LINE = 0,
    HTTP_STATE_HEADERS,
    HTTP_STATE_BODY,
    HTTP_STATE_DONE,
    HTTP_STATE_ERROR,
};

static_assert(sizeof(enum HttpMethod) == 1);
static_assert(sizeof(enum HttpParseResult) == 1);
static_assert(sizeof(enum HttpParseState) == 1);
static_assert(HTTP_MAX_HEADERS >= 16);

typedef struct http_header
{
    char name[HTTP_MAX_HEADER_NAME_LEN];
    char value[HTTP_MAX_HEADER_VAL_LEN];
} http_header_t;

typedef struct http_request
{
    enum HttpMethod method;
    char path[HTTP_MAX_PATH_LEN];
    char query[HTTP_MAX_QUERY_LEN];
    char version[HTTP_MAX_VERSION_LEN];
    http_header_t headers[HTTP_MAX_HEADERS];
    size_t header_count;
    size_t content_length;
    bool has_content_length;
    bool has_host;
    bool saw_conn_close;
    bool keep_alive;
    uint8_t* body;
    size_t body_len;
} http_request_t;

typedef struct http_parser
{
    enum HttpParseState state;
    uint16_t error_status;
    size_t total_header_bytes;
} http_parser_t;

void http_parser_init(http_parser_t* parser);
void http_request_init(http_request_t* req);
void http_request_reset(http_request_t* req);

[[nodiscard]] enum HttpParseResult http_parse_request(
    http_parser_t* parser,
    http_request_t* req,
    const uint8_t* data,
    size_t len,
    size_t* consumed);

[[nodiscard]] const char* http_request_get_header(const http_request_t* req, const char* name);
[[nodiscard]] const char* http_method_str(enum HttpMethod method);
[[nodiscard]] bool http_path_is_safe(const char* path);

#endif // CRAFT_REACTOR_HTTP_PARSER_H
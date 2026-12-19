#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "http_parser.h"

#include <stdlib.h>
#include <string.h>

static uint8_t ascii_lower(uint8_t c)
{
    if (c >= 'A' && c <= 'Z')
    {
        return (uint8_t)(c + ('a' - 'A'));
    }
    return c;
}

[[nodiscard]] static bool ascii_ieq_n(const char* a, size_t a_len, const char* b)
{
    auto b_len = strlen(b);
    if (a_len != b_len)
    {
        return false;
    }
    for (size_t i = 0; i < a_len; ++i)
    {
        if (ascii_lower((uint8_t)a[i]) != ascii_lower((uint8_t)b[i]))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] static bool is_http_tchar(uint8_t c)
{
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
    {
        return true;
    }
    switch (c)
    {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

[[nodiscard]] static int hex_val(uint8_t c)
{
    if (c >= '0' && c <= '9')
    {
        return (int)(c - '0');
    }
    if (c >= 'a' && c <= 'f')
    {
        return 10 + (int)(c - 'a');
    }
    if (c >= 'A' && c <= 'F')
    {
        return 10 + (int)(c - 'A');
    }
    return -1;
}

enum FindCrlfStatus : uint8_t
{
    CRLF_INCOMPLETE = 0,
    CRLF_FOUND,
    CRLF_INVALID,
};

[[nodiscard]] static enum FindCrlfStatus find_crlf(const uint8_t* data,
                                                   size_t len,
                                                   const uint8_t** out)
{
    *out = nullptr;
    for (size_t i = 0; i < len; ++i)
    {
        if (data[i] == '\n')
        {
            return CRLF_INVALID;
        }
        if (data[i] == '\r')
        {
            if (i + 1 == len)
            {
                return CRLF_INCOMPLETE;
            }
            if (data[i + 1] != '\n')
            {
                return CRLF_INVALID;
            }
            *out = data + i;
            return CRLF_FOUND;
        }
    }
    return CRLF_INCOMPLETE;
}

[[nodiscard]] static bool line_has_invalid_ctl(const uint8_t* line, size_t len, bool allow_tab)
{
    for (size_t i = 0; i < len; ++i)
    {
        auto c = line[i];
        if (c == '\0' || c == '\r' || c == '\n' || c == 0x7Fu)
        {
            return true;
        }
        if (c < 0x20u && !(allow_tab && c == '\t'))
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]] static bool parse_content_length(const char* val, size_t len, size_t* out)
{
    if (len == 0)
    {
        return false;
    }
    size_t acc = 0;
    for (size_t i = 0; i < len; ++i)
    {
        auto c = (uint8_t)val[i];
        if (c < '0' || c > '9')
        {
            return false;
        }
        auto digit = (size_t)(c - '0');
        if (acc > (HTTP_MAX_BODY_BYTES - digit) / 10)
        {
            return false;
        }
        acc = acc * 10 + digit;
    }
    *out = acc;
    return true;
}

static void parse_connection_header(const char* val,
                                    size_t len,
                                    bool* keep_alive,
                                    bool* saw_conn_close)
{
    bool saw_close = false;
    bool saw_keep_alive = false;

    size_t pos = 0;
    while (pos < len)
    {
        while (pos < len && (val[pos] == ' ' || val[pos] == '\t' || val[pos] == ','))
        {
            ++pos;
        }
        auto start = pos;
        while (pos < len && val[pos] != ',')
        {
            ++pos;
        }
        auto end = pos;
        while (end > start && (val[end - 1] == ' ' || val[end - 1] == '\t'))
        {
            --end;
        }
        auto tok_len = end - start;
        if (tok_len > 0)
        {
            if (ascii_ieq_n(val + start, tok_len, "close"))
            {
                saw_close = true;
            }
            else if (ascii_ieq_n(val + start, tok_len, "keep-alive"))
            {
                saw_keep_alive = true;
            }
        }
    }

    // Connection: close is sticky across multiple Connection header lines.
    if (saw_close)
    {
        *saw_conn_close = true;
        *keep_alive = false;
    }
    else if (saw_keep_alive && !*saw_conn_close)
    {
        *keep_alive = true;
    }
}

[[nodiscard]] static bool is_known_unsupported_method(const uint8_t* method, size_t len)
{
    static const char* const UNSUPPORTED[] = {
        "PUT", "DELETE", "OPTIONS", "PATCH", "TRACE", "CONNECT",
    };
    for (size_t i = 0; i < sizeof(UNSUPPORTED) / sizeof(UNSUPPORTED[0]); ++i)
    {
        auto ulen = strlen(UNSUPPORTED[i]);
        if (len == ulen && memcmp(method, UNSUPPORTED[i], ulen) == 0)
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]] static bool parse_request_line(http_parser_t* parser,
                                             http_request_t* req,
                                             const uint8_t* line,
                                             size_t line_len)
{
    parser->error_status = 400;
    if (line_len == 0 || line_has_invalid_ctl(line, line_len, false))
    {
        return false;
    }

    auto sp1 = (const uint8_t*)memchr(line, ' ', line_len);
    if (sp1 == nullptr || sp1 == line)
    {
        return false;
    }
    auto method_len = (size_t)(sp1 - line);
    for (size_t i = 0; i < method_len; ++i)
    {
        if (!is_http_tchar(line[i]))
        {
            return false;
        }
    }

    auto target_start = sp1 + 1;
    auto rem_after_sp1 = line_len - method_len - 1;
    auto sp2 = (const uint8_t*)memchr(target_start, ' ', rem_after_sp1);
    if (sp2 == nullptr || sp2 == target_start)
    {
        return false;
    }
    auto target_len = (size_t)(sp2 - target_start);

    auto ver_start = sp2 + 1;
    auto ver_len = (size_t)((line + line_len) - ver_start);
    if (ver_len == 0 || ver_len >= HTTP_MAX_VERSION_LEN)
    {
        return false;
    }
    // Reject extra spaces inside the version token.
    if (memchr(ver_start, ' ', ver_len) != nullptr)
    {
        return false;
    }

    if (ver_len == 8 && memcmp(ver_start, "HTTP/1.1", 8) == 0)
    {
        req->keep_alive = true;
    }
    else if (ver_len == 8 && memcmp(ver_start, "HTTP/1.0", 8) == 0)
    {
        req->keep_alive = false;
    }
    else
    {
        return false;
    }
    memcpy(req->version, ver_start, ver_len);
    req->version[ver_len] = '\0';

    // RFC 9112 §3.2: request-target MUST NOT contain a fragment component ('#').
    if (memchr(target_start, '#', target_len) != nullptr)
    {
        return false;
    }

    auto qmark = (const uint8_t*)memchr(target_start, '?', target_len);
    auto path_len = (qmark != nullptr) ? (size_t)(qmark - target_start) : target_len;
    if (path_len == 0 || path_len >= HTTP_MAX_PATH_LEN)
    {
        return false;
    }
    memcpy(req->path, target_start, path_len);
    req->path[path_len] = '\0';

    if (qmark != nullptr)
    {
        auto query_start = qmark + 1;
        auto query_len = target_len - path_len - 1;
        if (query_len >= HTTP_MAX_QUERY_LEN)
        {
            return false;
        }
        memcpy(req->query, query_start, query_len);
        req->query[query_len] = '\0';
    }
    else
    {
        req->query[0] = '\0';
    }

    if (!http_path_is_safe(req->path))
    {
        return false;
    }

    if (method_len == 3 && memcmp(line, "GET", 3) == 0)
    {
        req->method = HTTP_METHOD_GET;
    }
    else if (method_len == 4 && memcmp(line, "HEAD", 4) == 0)
    {
        req->method = HTTP_METHOD_HEAD;
    }
    else if (method_len == 4 && memcmp(line, "POST", 4) == 0)
    {
        req->method = HTTP_METHOD_POST;
    }
    else if (is_known_unsupported_method(line, method_len))
    {
        parser->error_status = 405;
        return false;
    }
    else
    {
        parser->error_status = 501;
        return false;
    }

    parser->error_status = 0;
    return true;
}

[[nodiscard]] static bool parse_header_line(http_request_t* req,
                                            const uint8_t* line,
                                            size_t line_len)
{
    if (line_has_invalid_ctl(line, line_len, true))
    {
        return false;
    }

    auto colon = (const uint8_t*)memchr(line, ':', line_len);
    if (colon == nullptr || colon == line)
    {
        return false;
    }

    auto name_len = (size_t)(colon - line);
    if (name_len >= HTTP_MAX_HEADER_NAME_LEN)
    {
        return false;
    }
    for (size_t i = 0; i < name_len; ++i)
    {
        if (!is_http_tchar(line[i]))
        {
            return false;
        }
    }

    auto val_start = colon + 1;
    auto val_end = line + line_len;
    while (val_start < val_end && (*val_start == ' ' || *val_start == '\t'))
    {
        ++val_start;
    }
    while (val_end > val_start && (val_end[-1] == ' ' || val_end[-1] == '\t'))
    {
        --val_end;
    }
    auto val_len = (size_t)(val_end - val_start);
    if (val_len >= HTTP_MAX_HEADER_VAL_LEN)
    {
        return false;
    }

    if (req->header_count >= HTTP_MAX_HEADERS)
    {
        return false;
    }
    auto hdr = &req->headers[req->header_count++];
    memcpy(hdr->name, line, name_len);
    hdr->name[name_len] = '\0';
    memcpy(hdr->value, val_start, val_len);
    hdr->value[val_len] = '\0';

    if (ascii_ieq_n(hdr->name, name_len, "Content-Length"))
    {
        size_t parsed_cl = 0;
        if (!parse_content_length(hdr->value, val_len, &parsed_cl))
        {
            return false;
        }
        if (req->has_content_length && req->content_length != parsed_cl)
        {
            return false;
        }
        req->has_content_length = true;
        req->content_length = parsed_cl;
    }
    else if (ascii_ieq_n(hdr->name, name_len, "Transfer-Encoding"))
    {
        // Reject Transfer-Encoding to prevent CL/TE request smuggling.
        return false;
    }
    else if (ascii_ieq_n(hdr->name, name_len, "Host"))
    {
        if (req->has_host || val_len == 0)
        {
            return false;
        }
        for (size_t i = 0; i < val_len; ++i)
        {
            if (hdr->value[i] == ' ' || hdr->value[i] == '\t')
            {
                return false;
            }
        }
        req->has_host = true;
    }
    else if (ascii_ieq_n(hdr->name, name_len, "Connection"))
    {
        parse_connection_header(hdr->value, val_len, &req->keep_alive, &req->saw_conn_close);
    }

    return true;
}

void http_parser_init(http_parser_t* parser)
{
    if (parser == nullptr)
    {
        return;
    }
    *parser = (http_parser_t)
    {
    };
    parser->state = HTTP_STATE_REQUEST_LINE;
}

void http_request_init(http_request_t* req)
{
    if (req == nullptr)
    {
        return;
    }
    *req = (http_request_t)
    {
    };
}

void http_request_reset(http_request_t* req)
{
    if (req == nullptr)
    {
        return;
    }
    free(req->body);
    *req = (http_request_t)
    {
    };
}

enum HttpParseResult http_parse_request(http_parser_t* parser,
                                        http_request_t* req,
                                        const uint8_t* data,
                                        size_t len,
                                        size_t* consumed)
{
    if (consumed != nullptr)
    {
        *consumed = 0;
    }
    if (parser == nullptr || req == nullptr || consumed == nullptr)
    {
        return HTTP_PARSE_ERROR;
    }
    if (parser->state == HTTP_STATE_DONE)
    {
        return HTTP_PARSE_OK;
    }
    if (parser->state == HTTP_STATE_ERROR)
    {
        return HTTP_PARSE_ERROR;
    }
    if (len == 0)
    {
        return HTTP_PARSE_INCOMPLETE;
    }
    if (data == nullptr)
    {
        parser->state = HTTP_STATE_ERROR;
        return HTTP_PARSE_ERROR;
    }

    size_t pos = 0;

    while (parser->state != HTTP_STATE_DONE && parser->state != HTTP_STATE_ERROR)
    {
        switch (parser->state)
        {
        case HTTP_STATE_REQUEST_LINE:
            {
                const uint8_t* crlf = nullptr;
                auto crlf_st = find_crlf(data + pos, len - pos, &crlf);
                if (crlf_st == CRLF_INVALID)
                {
                    parser->error_status = 400;
                    parser->state = HTTP_STATE_ERROR;
                    *consumed = pos;
                    return HTTP_PARSE_ERROR;
                }
                if (crlf_st == CRLF_INCOMPLETE)
                {
                    if (len - pos > HTTP_MAX_HEADER_BYTES)
                    {
                        parser->error_status = 400;
                        parser->state = HTTP_STATE_ERROR;
                        *consumed = pos;
                        return HTTP_PARSE_ERROR;
                    }
                    *consumed = pos;
                    return HTTP_PARSE_INCOMPLETE;
                }

                auto line_len = (size_t)(crlf - (data + pos));
                parser->total_header_bytes += line_len + 2;
                if (parser->total_header_bytes > HTTP_MAX_HEADER_BYTES)
                {
                    parser->error_status = 400;
                    parser->state = HTTP_STATE_ERROR;
                    *consumed = pos;
                    return HTTP_PARSE_ERROR;
                }
                if (!parse_request_line(parser, req, data + pos, line_len))
                {
                    if (parser->error_status == 0)
                    {
                        parser->error_status = 400;
                    }
                    parser->state = HTTP_STATE_ERROR;
                    *consumed = pos;
                    return HTTP_PARSE_ERROR;
                }
                pos += line_len + 2;
                parser->state = HTTP_STATE_HEADERS;
                break;
            }

        case HTTP_STATE_HEADERS:
            {
                const uint8_t* crlf = nullptr;
                auto crlf_st = find_crlf(data + pos, len - pos, &crlf);
                if (crlf_st == CRLF_INVALID)
                {
                    parser->error_status = 400;
                    parser->state = HTTP_STATE_ERROR;
                    *consumed = pos;
                    return HTTP_PARSE_ERROR;
                }
                if (crlf_st == CRLF_INCOMPLETE)
                {
                    if (parser->total_header_bytes + (len - pos) > HTTP_MAX_HEADER_BYTES)
                    {
                        parser->error_status = 400;
                        parser->state = HTTP_STATE_ERROR;
                        *consumed = pos;
                        return HTTP_PARSE_ERROR;
                    }
                    *consumed = pos;
                    return HTTP_PARSE_INCOMPLETE;
                }

                auto line_len = (size_t)(crlf - (data + pos));
                parser->total_header_bytes += line_len + 2;
                if (parser->total_header_bytes > HTTP_MAX_HEADER_BYTES)
                {
                    parser->error_status = 400;
                    parser->state = HTTP_STATE_ERROR;
                    *consumed = pos;
                    return HTTP_PARSE_ERROR;
                }

                if (line_len == 0)
                {
                    pos += 2;
                    // RFC 9112 §3.2: HTTP/1.1 requests MUST include exactly one Host header.
                    if (strcmp(req->version, "HTTP/1.1") == 0 && !req->has_host)
                    {
                        parser->error_status = 400;
                        parser->state = HTTP_STATE_ERROR;
                        *consumed = pos;
                        return HTTP_PARSE_ERROR;
                    }
                    // Reject unexpected non-empty request body on GET/HEAD.
                    if ((req->method == HTTP_METHOD_GET || req->method == HTTP_METHOD_HEAD) &&
                        req->content_length > 0)
                    {
                        parser->error_status = 400;
                        parser->state = HTTP_STATE_ERROR;
                        *consumed = pos;
                        return HTTP_PARSE_ERROR;
                    }
                    if (req->content_length > 0)
                    {
                        req->body = (uint8_t*)malloc(req->content_length + 1);
                        if (req->body == nullptr)
                        {
                            parser->error_status = 500;
                            parser->state = HTTP_STATE_ERROR;
                            *consumed = pos;
                            return HTTP_PARSE_ERROR;
                        }
                        req->body_len = 0;
                        parser->state = HTTP_STATE_BODY;
                    }
                    else
                    {
                        parser->state = HTTP_STATE_DONE;
                        *consumed = pos;
                        return HTTP_PARSE_OK;
                    }
                }
                else
                {
                    if (!parse_header_line(req, data + pos, line_len))
                    {
                        parser->error_status = 400;
                        parser->state = HTTP_STATE_ERROR;
                        *consumed = pos;
                        return HTTP_PARSE_ERROR;
                    }
                    pos += line_len + 2;
                }
                break;
            }

        case HTTP_STATE_BODY:
            {
                auto remaining = req->content_length - req->body_len;
                auto avail = len - pos;
                if (avail == 0)
                {
                    *consumed = pos;
                    return HTTP_PARSE_INCOMPLETE;
                }
                auto take = (avail < remaining) ? avail : remaining;
                memcpy(req->body + req->body_len, data + pos, take);
                req->body_len += take;
                pos += take;

                if (req->body_len == req->content_length)
                {
                    req->body[req->body_len] = '\0';
                    parser->state = HTTP_STATE_DONE;
                    *consumed = pos;
                    return HTTP_PARSE_OK;
                }
                *consumed = pos;
                return HTTP_PARSE_INCOMPLETE;
            }

        case HTTP_STATE_DONE:
            *consumed = pos;
            return HTTP_PARSE_OK;

        case HTTP_STATE_ERROR:
            *consumed = pos;
            return HTTP_PARSE_ERROR;
        }
    }

    *consumed = pos;
    return (parser->state == HTTP_STATE_DONE) ? HTTP_PARSE_OK : HTTP_PARSE_ERROR;
}

const char* http_request_get_header(const http_request_t* req, const char* name)
{
    if (req == nullptr || name == nullptr)
    {
        return nullptr;
    }
    for (size_t i = 0; i < req->header_count; ++i)
    {
        auto hdr_len = strlen(req->headers[i].name);
        if (ascii_ieq_n(req->headers[i].name, hdr_len, name))
        {
            return req->headers[i].value;
        }
    }
    return nullptr;
}

const char* http_method_str(enum HttpMethod method)
{
    switch (method)
    {
    case HTTP_METHOD_GET:
        return "GET";
    case HTTP_METHOD_HEAD:
        return "HEAD";
    case HTTP_METHOD_POST:
        return "POST";
    case HTTP_METHOD_UNKNOWN:
    default:
        return "UNKNOWN";
    }
}

bool http_path_is_safe(const char* path)
{
    if (path == nullptr || path[0] != '/')
    {
        return false;
    }

    size_t seg_len = 0;
    size_t seg_dots = 0;

    for (size_t i = 0; path[i] != '\0'; ++i)
    {
        uint8_t c = (uint8_t)path[i];
        bool was_encoded = false;
        if (c == '%')
        {
            if (path[i + 1] == '\0' || path[i + 2] == '\0')
            {
                return false;
            }
            auto hi = hex_val((uint8_t)path[i + 1]);
            auto lo = hex_val((uint8_t)path[i + 2]);
            if (hi < 0 || lo < 0)
            {
                return false;
            }
            c = (uint8_t)((hi << 4) | lo);
            i += 2;
            was_encoded = true;
        }

        if (c == '\0' || c == '\\' || c < 0x20u || c == 0x7Fu)
        {
            return false;
        }
        if (was_encoded && c == '/')
        {
            return false;
        }

        if (c == '/')
        {
            if (seg_len == 2 && seg_dots == 2)
            {
                return false;
            }
            seg_len = 0;
            seg_dots = 0;
        }
        else
        {
            ++seg_len;
            if (c == '.')
            {
                ++seg_dots;
            }
        }
    }

    if (seg_len == 2 && seg_dots == 2)
    {
        return false;
    }
    return true;
}
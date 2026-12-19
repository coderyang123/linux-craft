#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kv_resp.h"

#include <inttypes.h>
#include <limits.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

constexpr size_t KV_RESP_BUF_MIN_CAP = 256U;
constexpr size_t KV_RESP_BUF_COMPACT_MIN = 4'096U;
constexpr size_t KV_RESP_HEADER_MAX_LINE = 64U;
constexpr unsigned KV_RESP_MAX_NESTING = 16U;

void kv_buf_init(kv_buf_t* buf)
{
    if (buf == nullptr)
    {
        return;
    }
    *buf = (kv_buf_t)
    {
    };
}

void kv_buf_free(kv_buf_t* buf)
{
    if (buf == nullptr)
    {
        return;
    }
    free(buf->data);
    *buf = (kv_buf_t)
    {
    };
}

void kv_buf_clear(kv_buf_t* buf)
{
    if (buf == nullptr)
    {
        return;
    }
    buf->read_pos = 0U;
    buf->len = 0U;
    if (buf->data != nullptr)
    {
        buf->data[0] = '\0';
    }
}

void kv_buf_consume(kv_buf_t* buf, size_t n)
{
    if (buf == nullptr || n == 0U)
    {
        return;
    }
    if (n >= buf->len)
    {
        kv_buf_clear(buf);
        return;
    }
    buf->read_pos += n;
    buf->len -= n;
    if (buf->read_pos >= KV_RESP_BUF_COMPACT_MIN && buf->read_pos >= buf->cap / 2U)
    {
        memmove(buf->data, buf->data + buf->read_pos, buf->len);
        buf->read_pos = 0U;
        buf->data[buf->len] = '\0';
    }
}

enum KvStatus kv_buf_reserve(kv_buf_t* buf, size_t extra)
{
    if (buf == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (buf->len >= SIZE_MAX || extra > SIZE_MAX - buf->len - 1U)
    {
        return KV_ERR_OOM;
    }
    auto needed = buf->len + extra + 1U;
    if (buf->cap > 0U && buf->read_pos + buf->len <= buf->cap)
    {
        auto tail_free = buf->cap - (buf->read_pos + buf->len);
        if (extra + 1U <= tail_free)
        {
            return KV_OK;
        }
        if (needed <= buf->cap)
        {
            if (buf->read_pos > 0U)
            {
                memmove(buf->data, buf->data + buf->read_pos, buf->len);
                buf->read_pos = 0U;
                buf->data[buf->len] = '\0';
            }
            return KV_OK;
        }
    }

    if (buf->read_pos > 0U && buf->data != nullptr)
    {
        memmove(buf->data, buf->data + buf->read_pos, buf->len);
        buf->read_pos = 0U;
        buf->data[buf->len] = '\0';
    }

    auto new_cap = buf->cap > 0U ? buf->cap : KV_RESP_BUF_MIN_CAP;
    while (new_cap < needed)
    {
        if (new_cap > SIZE_MAX / 2U)
        {
            new_cap = needed;
            break;
        }
        new_cap *= 2U;
    }

    char* grown = realloc(buf->data, new_cap);
    if (grown == nullptr)
    {
        return KV_ERR_OOM;
    }
    buf->data = grown;
    buf->cap = new_cap;
    return KV_OK;
}

enum KvStatus kv_buf_append(kv_buf_t* buf, const void* src, size_t n)
{
    if (buf == nullptr || (src == nullptr && n > 0U))
    {
        return KV_ERR_INVALID;
    }
    auto rc = kv_buf_reserve(buf, n);
    if (rc != KV_OK)
    {
        return rc;
    }
    auto write_off = buf->read_pos + buf->len;
    if (n > 0U)
    {
        memcpy(buf->data + write_off, src, n);
        buf->len += n;
        write_off += n;
    }
    buf->data[write_off] = '\0';
    return KV_OK;
}

enum KvStatus kv_buf_append_str(kv_buf_t* buf, const char* s)
{
    if (s == nullptr)
    {
        return KV_ERR_INVALID;
    }
    return kv_buf_append(buf, s, strlen(s));
}

void kv_resp_cmd_init(kv_resp_cmd_t* cmd)
{
    if (cmd == nullptr)
    {
        return;
    }
    *cmd = (kv_resp_cmd_t)
    {
    };
}

void kv_resp_cmd_free(kv_resp_cmd_t* cmd)
{
    if (cmd == nullptr)
    {
        return;
    }
    free(cmd->argv);
    kv_buf_free(&cmd->scratch);
    *cmd = (kv_resp_cmd_t)
    {
    };
}

[[nodiscard]] static bool cmd_ensure_cap(kv_resp_cmd_t* cmd, size_t needed)
{
    if (needed <= cmd->cap)
    {
        return true;
    }
    auto new_cap = cmd->cap > 0U ? cmd->cap : 8U;
    while (new_cap < needed)
    {
        if (new_cap > SIZE_MAX / 2U)
        {
            new_cap = needed;
            break;
        }
        new_cap *= 2U;
    }
    size_t alloc_bytes = 0U;
    if (ckd_mul(&alloc_bytes, new_cap, sizeof(kv_slice_t)))
    {
        return false;
    }
    kv_slice_t* grown = realloc(cmd->argv, alloc_bytes);
    if (grown == nullptr)
    {
        return false;
    }
    cmd->argv = grown;
    cmd->cap = new_cap;
    return true;
}

[[nodiscard]] static bool find_crlf(
    const char* buf,
    size_t len,
    size_t start,
    size_t* out_cr_pos
)
{
    size_t pos = start;
    while (pos < len)
    {
        const char* cr = memchr(buf + pos, '\r', len - pos);
        if (cr == nullptr)
        {
            return false;
        }
        auto cr_idx = (size_t)(cr - buf);
        if (cr_idx + 1U >= len)
        {
            return false;
        }
        if (buf[cr_idx + 1U] == '\n')
        {
            *out_cr_pos = cr_idx;
            return true;
        }
        pos = cr_idx + 1U;
    }
    return false;
}

[[nodiscard]] static bool parse_i64_strict(const char* s, size_t len, int64_t* out)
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
        auto digit = (uint64_t)(s[i] - '0');
        if (acc > (limit - digit) / 10U)
        {
            return false;
        }
        acc = acc * 10U + digit;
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

[[nodiscard]] static enum KvRespStatus parse_multibulk(
    const char* buf,
    size_t len,
    kv_resp_cmd_t* out
)
{
    size_t cr_pos = 0U;
    if (!find_crlf(buf, len, 1U, &cr_pos))
    {
        return len > KV_RESP_HEADER_MAX_LINE ? KV_RESP_ERROR : KV_RESP_INCOMPLETE;
    }

    int64_t argc_i64 = 0;
    if (!parse_i64_strict(buf + 1, cr_pos - 1U, &argc_i64))
    {
        return KV_RESP_ERROR;
    }
    if (argc_i64 < 0 || (size_t)argc_i64 > KV_MAX_ARGS)
    {
        return KV_RESP_ERROR;
    }

    auto argc = (size_t)argc_i64;
    if (!cmd_ensure_cap(out, argc))
    {
        return KV_RESP_ERROR;
    }

    auto pos = cr_pos + 2U;
    for (size_t i = 0; i < argc; ++i)
    {
        if (pos >= len)
        {
            return KV_RESP_INCOMPLETE;
        }
        if (buf[pos] != '$')
        {
            return KV_RESP_ERROR;
        }

        size_t bulk_cr = 0U;
        if (!find_crlf(buf, len, pos + 1U, &bulk_cr))
        {
            return (len - pos) > KV_RESP_HEADER_MAX_LINE ? KV_RESP_ERROR : KV_RESP_INCOMPLETE;
        }

        int64_t blen_i64 = 0;
        if (!parse_i64_strict(buf + pos + 1U, bulk_cr - (pos + 1U), &blen_i64))
        {
            return KV_RESP_ERROR;
        }
        if (blen_i64 < 0 || (size_t)blen_i64 > KV_MAX_VAL_LEN)
        {
            return KV_RESP_ERROR;
        }

        auto blen = (size_t)blen_i64;
        pos = bulk_cr + 2U;
        if (len - pos < blen + 2U)
        {
            return KV_RESP_INCOMPLETE;
        }
        if (buf[pos + blen] != '\r' || buf[pos + blen + 1U] != '\n')
        {
            return KV_RESP_ERROR;
        }

        out->argv[i] = (kv_slice_t)
        {
            .data = buf + pos,
            .len = blen,
        };
        pos += blen + 2U;
    }

    out->argc = argc;
    out->consumed = pos;
    return KV_RESP_OK;
}

[[nodiscard]] static enum KvRespStatus parse_inline(
    const char* buf,
    size_t len,
    kv_resp_cmd_t* out
)
{
    const char* nl = memchr(buf, '\n', len);
    if (nl == nullptr)
    {
        return len > KV_MAX_INLINE_LEN ? KV_RESP_ERROR : KV_RESP_INCOMPLETE;
    }

    auto line_end = (size_t)(nl - buf);
    auto consumed = line_end + 1U;
    if (line_end > 0U && buf[line_end - 1U] == '\r')
    {
        line_end--;
    }

    size_t argc = 0U;
    size_t pos = 0U;
    while (pos < line_end)
    {
        while (pos < line_end && (buf[pos] == ' ' || buf[pos] == '\t'))
        {
            pos++;
        }
        if (pos >= line_end)
        {
            break;
        }
        if (argc >= KV_MAX_ARGS || !cmd_ensure_cap(out, argc + 1U))
        {
            return KV_RESP_ERROR;
        }

        if (buf[pos] == '"')
        {
            pos++;
            auto start = pos;
            bool has_escape = false;
            while (pos < line_end && buf[pos] != '"')
            {
                if (buf[pos] == '\\')
                {
                    has_escape = true;
                    if (pos + 1U >= line_end)
                    {
                        return KV_RESP_ERROR;
                    }
                    pos += 2U;
                    continue;
                }
                pos++;
            }
            if (pos >= line_end || buf[pos] != '"')
            {
                return KV_RESP_ERROR;
            }
            auto close_pos = pos;
            pos++;
            // Closing quote must be followed by whitespace or end-of-line.
            if (pos < line_end && buf[pos] != ' ' && buf[pos] != '\t')
            {
                return KV_RESP_ERROR;
            }
            if (!has_escape)
            {
                out->argv[argc++] = (kv_slice_t)
                {
                    .data = buf + start,
                    .len = close_pos - start,
                };
            }
            else
            {
                if (out->scratch.len == 0U && kv_buf_reserve(&out->scratch, line_end) != KV_OK)
                {
                    return KV_RESP_ERROR;
                }
                auto arg_off = out->scratch.read_pos + out->scratch.len;
                size_t arg_len = 0U;
                for (size_t q = start; q < close_pos; ++q)
                {
                    char ch = buf[q];
                    if (ch == '\\')
                    {
                        char esc = buf[++q];
                        switch (esc)
                        {
                        case '"':
                            ch = '"';
                            break;
                        case '\\':
                            ch = '\\';
                            break;
                        case 'n':
                            ch = '\n';
                            break;
                        case 'r':
                            ch = '\r';
                            break;
                        case 't':
                            ch = '\t';
                            break;
                        default:
                            ch = esc;
                            break;
                        }
                    }
                    out->scratch.data[arg_off + arg_len] = ch;
                    arg_len++;
                }
                out->scratch.len += arg_len;
                out->scratch.data[arg_off + arg_len] = '\0';
                out->argv[argc++] = (kv_slice_t)
                {
                    .data = out->scratch.data + arg_off,
                    .len = arg_len,
                };
            }
        }
        else
        {
            auto start = pos;
            while (pos < line_end && buf[pos] != ' ' && buf[pos] != '\t')
            {
                pos++;
            }
            out->argv[argc++] = (kv_slice_t)
            {
                .data = buf + start,
                .len = pos - start,
            };
        }
    }

    out->argc = argc;
    out->consumed = consumed;
    return KV_RESP_OK;
}

enum KvRespStatus kv_resp_parse_command(const char* buf, size_t len, kv_resp_cmd_t* out)
{
    if (buf == nullptr || out == nullptr)
    {
        return KV_RESP_ERROR;
    }
    out->argc = 0U;
    out->consumed = 0U;
    kv_buf_clear(&out->scratch);
    if (len == 0U)
    {
        return KV_RESP_INCOMPLETE;
    }

    if (buf[0] == '*')
    {
        return parse_multibulk(buf, len, out);
    }
    return parse_inline(buf, len, out);
}

enum KvStatus kv_resp_write_simple(kv_buf_t* out, const char* msg)
{
    if (out == nullptr || msg == nullptr)
    {
        return KV_ERR_INVALID;
    }
    auto rc = kv_buf_append(out, "+", 1U);
    if (rc != KV_OK)
    {
        return rc;
    }
    rc = kv_buf_append_str(out, msg);
    if (rc != KV_OK)
    {
        return rc;
    }
    return kv_buf_append(out, "\r\n", 2U);
}

enum KvStatus kv_resp_write_error(kv_buf_t* out, const char* err)
{
    if (out == nullptr || err == nullptr)
    {
        return KV_ERR_INVALID;
    }
    auto err_len = strlen(err);
    if (err_len > SIZE_MAX - 3U)
    {
        return KV_ERR_OOM;
    }
    // Reserve upfront so OOM cannot leave a partial error frame.
    auto rc = kv_buf_reserve(out, 1U + err_len + 2U);
    if (rc != KV_OK)
    {
        return rc;
    }
    auto dst = out->data + out->read_pos + out->len;
    dst[0] = '-';
    for (size_t i = 0; i < err_len; ++i)
    {
        auto ch = err[i];
        // Prevent RESP2 CRLF frame injection inside error messages.
        dst[1U + i] = (char)((ch == '\r' || ch == '\n' || ch == '\0') ? ' ' : ch);
    }
    dst[1U + err_len] = '\r';
    dst[2U + err_len] = '\n';
    dst[3U + err_len] = '\0';
    out->len += 1U + err_len + 2U;
    return KV_OK;
}

enum KvStatus kv_resp_write_int(kv_buf_t* out, int64_t val)
{
    if (out == nullptr)
    {
        return KV_ERR_INVALID;
    }
    char tmp[32] = {};
    auto n = snprintf(tmp, sizeof(tmp), ":%" PRId64 "\r\n", val);
    if (n < 0 || (size_t)n >= sizeof(tmp))
    {
        return KV_ERR_INVALID;
    }
    return kv_buf_append(out, tmp, (size_t)n);
}

enum KvStatus kv_resp_write_bulk(kv_buf_t* out, const char* data, size_t len)
{
    if (out == nullptr || (data == nullptr && len > 0U))
    {
        return KV_ERR_INVALID;
    }
    char hdr[32] = {};
    auto n = snprintf(hdr, sizeof(hdr), "$%zu\r\n", len);
    if (n < 0 || (size_t)n >= sizeof(hdr))
    {
        return KV_ERR_INVALID;
    }
    auto rc = kv_buf_append(out, hdr, (size_t)n);
    if (rc != KV_OK)
    {
        return rc;
    }
    if (len > 0U)
    {
        rc = kv_buf_append(out, data, len);
        if (rc != KV_OK)
        {
            return rc;
        }
    }
    return kv_buf_append(out, "\r\n", 2U);
}

enum KvStatus kv_resp_write_null_bulk(kv_buf_t* out)
{
    if (out == nullptr)
    {
        return KV_ERR_INVALID;
    }
    return kv_buf_append(out, "$-1\r\n", 5U);
}

enum KvStatus kv_resp_write_array_header(kv_buf_t* out, size_t count)
{
    if (out == nullptr)
    {
        return KV_ERR_INVALID;
    }
    char hdr[32] = {};
    auto n = snprintf(hdr, sizeof(hdr), "*%zu\r\n", count);
    if (n < 0 || (size_t)n >= sizeof(hdr))
    {
        return KV_ERR_INVALID;
    }
    return kv_buf_append(out, hdr, (size_t)n);
}

enum KvStatus kv_resp_encode_argv(kv_buf_t* out, const kv_slice_t* argv, size_t argc)
{
    if (out == nullptr || (argv == nullptr && argc > 0U))
    {
        return KV_ERR_INVALID;
    }
    auto rc = kv_resp_write_array_header(out, argc);
    if (rc != KV_OK)
    {
        return rc;
    }
    for (size_t i = 0; i < argc; ++i)
    {
        rc = kv_resp_write_bulk(out, argv[i].data, argv[i].len);
        if (rc != KV_OK)
        {
            return rc;
        }
    }
    return KV_OK;
}

[[nodiscard]] static enum KvRespStatus format_reply_rec(
    const char* buf,
    size_t len,
    size_t* pos,
    kv_buf_t* pretty_out,
    unsigned depth
)
{
    if (depth > KV_RESP_MAX_NESTING)
    {
        return KV_RESP_ERROR;
    }
    if (*pos >= len)
    {
        return KV_RESP_INCOMPLETE;
    }

    auto type = buf[*pos];
    size_t max_line = 0U;
    switch (type)
    {
    case '+':
    case '-':
        max_line = KV_MAX_INLINE_LEN;
        break;
    case ':':
    case '$':
    case '*':
        max_line = KV_RESP_HEADER_MAX_LINE;
        break;
    default:
        return KV_RESP_ERROR;
    }

    size_t cr_pos = 0U;
    if (!find_crlf(buf, len, *pos + 1U, &cr_pos))
    {
        return (len - *pos) > max_line ? KV_RESP_ERROR : KV_RESP_INCOMPLETE;
    }

    auto payload_start = *pos + 1U;
    auto payload_len = cr_pos - payload_start;
    if (payload_len > max_line)
    {
        return KV_RESP_ERROR;
    }
    auto next_pos = cr_pos + 2U;

    switch (type)
    {
    case '+':
        if (kv_buf_append(pretty_out, buf + payload_start, payload_len) != KV_OK)
        {
            return KV_RESP_ERROR;
        }
        *pos = next_pos;
        return KV_RESP_OK;

    case '-':
        if (kv_buf_append_str(pretty_out, "(error) ") != KV_OK
            || kv_buf_append(pretty_out, buf + payload_start, payload_len) != KV_OK)
        {
            return KV_RESP_ERROR;
        }
        *pos = next_pos;
        return KV_RESP_OK;

    case ':':
        {
            int64_t ival = 0;
            if (!parse_i64_strict(buf + payload_start, payload_len, &ival))
            {
                return KV_RESP_ERROR;
            }
            if (kv_buf_append_str(pretty_out, "(integer) ") != KV_OK
                || kv_buf_append(pretty_out, buf + payload_start, payload_len) != KV_OK)
            {
                return KV_RESP_ERROR;
            }
            *pos = next_pos;
            return KV_RESP_OK;
        }

    case '$':
        {
            int64_t blen = 0;
            if (!parse_i64_strict(buf + payload_start, payload_len, &blen))
            {
                return KV_RESP_ERROR;
            }
            if (blen < -1)
            {
                return KV_RESP_ERROR;
            }
            if (blen == -1)
            {
                if (kv_buf_append_str(pretty_out, "(nil)") != KV_OK)
                {
                    return KV_RESP_ERROR;
                }
                *pos = next_pos;
                return KV_RESP_OK;
            }
            if ((size_t)blen > KV_MAX_VAL_LEN)
            {
                return KV_RESP_ERROR;
            }
            auto ulen = (size_t)blen;
            if (len - next_pos < ulen + 2U)
            {
                return KV_RESP_INCOMPLETE;
            }
            if (buf[next_pos + ulen] != '\r' || buf[next_pos + ulen + 1U] != '\n')
            {
                return KV_RESP_ERROR;
            }

            const char* has_nl = memchr(buf + next_pos, '\n', ulen);
            if (has_nl != nullptr)
            {
                if (kv_buf_append(pretty_out, buf + next_pos, ulen) != KV_OK)
                {
                    return KV_RESP_ERROR;
                }
            }
            else
            {
                if (kv_buf_append(pretty_out, "\"", 1U) != KV_OK
                    || kv_buf_append(pretty_out, buf + next_pos, ulen) != KV_OK
                    || kv_buf_append(pretty_out, "\"", 1U) != KV_OK)
                {
                    return KV_RESP_ERROR;
                }
            }
            *pos = next_pos + ulen + 2U;
            return KV_RESP_OK;
        }

    case '*':
        {
            int64_t count = 0;
            if (!parse_i64_strict(buf + payload_start, payload_len, &count))
            {
                return KV_RESP_ERROR;
            }
            if (count < -1)
            {
                return KV_RESP_ERROR;
            }
            if (count == -1)
            {
                if (kv_buf_append_str(pretty_out, "(nil)") != KV_OK)
                {
                    return KV_RESP_ERROR;
                }
                *pos = next_pos;
                return KV_RESP_OK;
            }
            if (count == 0)
            {
                if (kv_buf_append_str(pretty_out, "(empty array)") != KV_OK)
                {
                    return KV_RESP_ERROR;
                }
                *pos = next_pos;
                return KV_RESP_OK;
            }

            // Every RESP2 element requires at least 3 wire bytes (e.g. "+x\r\n" or ":\r\n").
            if ((uint64_t)count > (uint64_t)((len - next_pos) / 3U))
            {
                return KV_RESP_INCOMPLETE;
            }

            auto cur_pos = next_pos;
            for (int64_t i = 0; i < count; ++i)
            {
                if ((uint64_t)(count - i) > (uint64_t)((len - cur_pos) / 3U))
                {
                    return KV_RESP_INCOMPLETE;
                }
                char prefix[32] = {};
                auto pn = snprintf(prefix, sizeof(prefix), "%" PRId64 ") ", i + 1);
                if (pn < 0 || (size_t)pn >= sizeof(prefix))
                {
                    return KV_RESP_ERROR;
                }
                if (i > 0 && kv_buf_append(pretty_out, "\n", 1U) != KV_OK)
                {
                    return KV_RESP_ERROR;
                }
                if (kv_buf_append(pretty_out, prefix, (size_t)pn) != KV_OK)
                {
                    return KV_RESP_ERROR;
                }
                auto elem_rc = format_reply_rec(buf, len, &cur_pos, pretty_out, depth + 1U);
                if (elem_rc != KV_RESP_OK)
                {
                    return elem_rc;
                }
            }
            *pos = cur_pos;
            return KV_RESP_OK;
        }

    default:
        return KV_RESP_ERROR;
    }
}

enum KvRespStatus kv_resp_format_reply(
    const char* buf,
    size_t len,
    kv_buf_t* pretty_out,
    size_t* consumed
)
{
    if (buf == nullptr || pretty_out == nullptr || consumed == nullptr)
    {
        return KV_RESP_ERROR;
    }
    kv_buf_clear(pretty_out);
    *consumed = 0U;

    size_t pos = 0U;
    auto rc = format_reply_rec(buf, len, &pos, pretty_out, 0U);
    if (rc != KV_RESP_OK)
    {
        kv_buf_clear(pretty_out);
        return rc;
    }
    *consumed = pos;
    return KV_RESP_OK;
}
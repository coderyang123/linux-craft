#ifndef CRAFT_KV_RESP_H
#define CRAFT_KV_RESP_H

#include "kv_common.h"

enum KvRespStatus : uint8_t
{
    KV_RESP_OK = 0,
    KV_RESP_INCOMPLETE,
    KV_RESP_ERROR,
};

typedef struct kv_buf
{
    char* data;
    size_t read_pos;
    size_t len;
    size_t cap;
} kv_buf_t;

typedef struct kv_resp_cmd
{
    kv_slice_t* argv;
    size_t argc;
    size_t cap;
    size_t consumed;
    kv_buf_t scratch;
} kv_resp_cmd_t;

void kv_buf_init(kv_buf_t* buf);
void kv_buf_free(kv_buf_t* buf);
void kv_buf_clear(kv_buf_t* buf);
void kv_buf_consume(kv_buf_t* buf, size_t n);

[[nodiscard]] static inline const char* kv_buf_data(const kv_buf_t* buf)
{
    if (buf == nullptr || buf->data == nullptr)
    {
        return "";
    }
    return buf->data + buf->read_pos;
}

[[nodiscard]] static inline size_t kv_buf_len(const kv_buf_t* buf)
{
    return buf != nullptr ? buf->len : 0U;
}

[[nodiscard]] enum KvStatus kv_buf_reserve(kv_buf_t* buf, size_t extra);
[[nodiscard]] enum KvStatus kv_buf_append(kv_buf_t* buf, const void* src, size_t n);
[[nodiscard]] enum KvStatus kv_buf_append_str(kv_buf_t* buf, const char* s);

void kv_resp_cmd_init(kv_resp_cmd_t* cmd);
void kv_resp_cmd_free(kv_resp_cmd_t* cmd);

[[nodiscard]] enum KvRespStatus kv_resp_parse_command(
    const char* buf,
    size_t len,
    kv_resp_cmd_t* out
);

[[nodiscard]] enum KvStatus kv_resp_write_simple(kv_buf_t* out, const char* msg);
[[nodiscard]] enum KvStatus kv_resp_write_error(kv_buf_t* out, const char* err);
[[nodiscard]] enum KvStatus kv_resp_write_int(kv_buf_t* out, int64_t val);
[[nodiscard]] enum KvStatus kv_resp_write_bulk(kv_buf_t* out, const char* data, size_t len);
[[nodiscard]] enum KvStatus kv_resp_write_null_bulk(kv_buf_t* out);
[[nodiscard]] enum KvStatus kv_resp_write_array_header(kv_buf_t* out, size_t count);
[[nodiscard]] enum KvStatus kv_resp_encode_argv(
    kv_buf_t* out,
    const kv_slice_t* argv,
    size_t argc
);

// Parses a single RESP2 reply frame and appends a human-readable representation to pretty_out.
[[nodiscard]] enum KvRespStatus kv_resp_format_reply(
    const char* buf,
    size_t len,
    kv_buf_t* pretty_out,
    size_t* consumed
);

#endif // CRAFT_KV_RESP_H
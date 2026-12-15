#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kv_wal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr uint32_t KV_WAL_CRC32_POLY = 0xEDB8'8320U;
constexpr int64_t KV_WAL_EVERYSEC_MS = 1'000;
constexpr size_t KV_WAL_STACK_FRAME_CAP = 4'096U;

static_assert(KV_WAL_HEADER_SIZE == 21U);

[[nodiscard]] static uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; ++i)
    {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8U; ++bit)
        {
            uint32_t mask = (crc & 1U) != 0U ? 0xFFFF'FFFFU : 0U;
            crc = (crc >> 1) ^ (KV_WAL_CRC32_POLY & mask);
        }
    }
    return crc;
}

uint32_t kv_crc32(const uint8_t* data, size_t len)
{
    if (data == nullptr || len == 0U)
    {
        return 0U;
    }
    return ~crc32_update(0xFFFF'FFFFU, data, len);
}

static void put_u32_le(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)(v & 0xFFU);
    out[1] = (uint8_t)((v >> 8) & 0xFFU);
    out[2] = (uint8_t)((v >> 16) & 0xFFU);
    out[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void put_u64_le(uint8_t out[8], uint64_t v)
{
    for (unsigned i = 0; i < 8U; ++i)
    {
        out[i] = (uint8_t)((v >> (i * 8U)) & 0xFFU);
    }
}

[[nodiscard]] static uint32_t get_u32_le(const uint8_t in[4])
{
    return (uint32_t)in[0]
        | ((uint32_t)in[1] << 8)
        | ((uint32_t)in[2] << 16)
        | ((uint32_t)in[3] << 24);
}

[[nodiscard]] static uint64_t get_u64_le(const uint8_t in[8])
{
    uint64_t v = 0U;
    for (unsigned i = 0; i < 8U; ++i)
    {
        v |= ((uint64_t)in[i] << (i * 8U));
    }
    return v;
}

[[nodiscard]] static enum KvStatus write_all_fd(int fd, const uint8_t* data, size_t len)
{
    size_t written = 0U;
    while (written < len)
    {
        auto n = write(fd, data + written, len - written);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return KV_ERR_IO;
        }
        if (n == 0)
        {
            return KV_ERR_IO;
        }
        written += (size_t)n;
    }
    return KV_OK;
}

[[nodiscard]] static int read_exact_fd(int fd, uint8_t* buf, size_t n, size_t* out_read)
{
    size_t total = 0U;
    while (total < n)
    {
        auto r = read(fd, buf + total, n - total);
        if (r < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            *out_read = total;
            return -1;
        }
        if (r == 0)
        {
            break;
        }
        total += (size_t)r;
    }
    *out_read = total;
    return 0;
}

[[nodiscard]] static enum KvStatus write_wal_record_fd(
    int fd,
    enum KvWalOp op,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms,
    size_t* out_total_bytes
)
{
    if (key_len > KV_MAX_KEY_LEN || val_len > KV_MAX_VAL_LEN)
    {
        return KV_ERR_INVALID;
    }

    uint8_t hdr[KV_WAL_HEADER_SIZE] = {};
    hdr[4] = (uint8_t)op;
    put_u32_le(hdr + 5, (uint32_t)key_len);
    put_u32_le(hdr + 9, (uint32_t)val_len);
    put_u64_le(hdr + 13, (uint64_t)expire_at_ms);

    uint32_t crc = 0xFFFF'FFFFU;
    crc = crc32_update(crc, hdr + 4, KV_WAL_HEADER_SIZE - 4U);
    if (key_len > 0U)
    {
        crc = crc32_update(crc, (const uint8_t*)key, key_len);
    }
    if (val_len > 0U)
    {
        crc = crc32_update(crc, (const uint8_t*)val, val_len);
    }
    put_u32_le(hdr, ~crc);

    auto total_len = KV_WAL_HEADER_SIZE + key_len + val_len;
    if (total_len <= KV_WAL_STACK_FRAME_CAP)
    {
        uint8_t frame[KV_WAL_STACK_FRAME_CAP] = {};
        memcpy(frame, hdr, KV_WAL_HEADER_SIZE);
        if (key_len > 0U)
        {
            memcpy(frame + KV_WAL_HEADER_SIZE, key, key_len);
        }
        if (val_len > 0U)
        {
            memcpy(frame + KV_WAL_HEADER_SIZE + key_len, val, val_len);
        }
        auto rc = write_all_fd(fd, frame, total_len);
        if (rc != KV_OK)
        {
            return rc;
        }
    }
    else
    {
        auto rc = write_all_fd(fd, hdr, KV_WAL_HEADER_SIZE);
        if (rc != KV_OK)
        {
            return rc;
        }
        if (key_len > 0U)
        {
            rc = write_all_fd(fd, (const uint8_t*)key, key_len);
            if (rc != KV_OK)
            {
                return rc;
            }
        }
        if (val_len > 0U)
        {
            rc = write_all_fd(fd, (const uint8_t*)val, val_len);
            if (rc != KV_OK)
            {
                return rc;
            }
        }
    }

    if (out_total_bytes != nullptr)
    {
        *out_total_bytes = total_len;
    }
    return KV_OK;
}

static void fsync_parent_dir(const char* file_path)
{
    const char* slash = strrchr(file_path, '/');
    char* dir_path = nullptr;
    if (slash == nullptr)
    {
        dir_path = strdup(".");
    }
    else if (slash == file_path)
    {
        dir_path = strdup("/");
    }
    else
    {
        auto dir_len = (size_t)(slash - file_path);
        dir_path = malloc(dir_len + 1U);
        if (dir_path != nullptr)
        {
            memcpy(dir_path, file_path, dir_len);
            dir_path[dir_len] = '\0';
        }
    }
    if (dir_path == nullptr)
    {
        return;
    }
    auto dir_fd = open(dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd >= 0)
    {
        (void)fsync(dir_fd);
        close(dir_fd);
    }
    free(dir_path);
}

enum KvStatus kv_wal_open(kv_wal_t* wal, const char* path, enum KvFsyncPolicy policy)
{
    if (wal == nullptr)
    {
        return KV_ERR_INVALID;
    }
    *wal = (kv_wal_t)
    {
    };
    wal->fd = -1;
    wal->fsync_policy = policy;
    wal->last_sync_ms = kv_monotonic_ms();

    if (path == nullptr || path[0] == '\0')
    {
        return KV_OK;
    }

    auto fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        return KV_ERR_IO;
    }

    struct stat st = {};
    if (fstat(fd, &st) < 0)
    {
        close(fd);
        return KV_ERR_IO;
    }

    if (lseek(fd, 0, SEEK_END) < 0)
    {
        close(fd);
        return KV_ERR_IO;
    }

    wal->path = strdup(path);
    if (wal->path == nullptr)
    {
        close(fd);
        return KV_ERR_OOM;
    }
    wal->fd = fd;
    wal->bytes_written = st.st_size > 0 ? (uint64_t)st.st_size : 0U;
    return KV_OK;
}

void kv_wal_close(kv_wal_t* wal)
{
    if (wal == nullptr)
    {
        return;
    }
    if (wal->fd >= 0)
    {
        if (wal->dirty)
        {
            (void)kv_wal_sync(wal);
        }
        close(wal->fd);
        wal->fd = -1;
    }
    free(wal->path);
    wal->path = nullptr;
    wal->dirty = false;
}

enum KvStatus kv_wal_append_set(
    kv_wal_t* wal,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms
)
{
    if (wal == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (wal->fd < 0)
    {
        return KV_OK;
    }

    size_t written = 0U;
    auto rc = write_wal_record_fd(
        wal->fd, KV_WAL_OP_SET, key, key_len, val, val_len, expire_at_ms, &written
    );
    if (rc != KV_OK)
    {
        return rc;
    }
    wal->bytes_written += written;
    wal->dirty = true;

    if (wal->fsync_policy == KV_FSYNC_ALWAYS)
    {
        return kv_wal_sync(wal);
    }
    return KV_OK;
}

enum KvStatus kv_wal_append_del(kv_wal_t* wal, const char* key, size_t key_len)
{
    if (wal == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (wal->fd < 0)
    {
        return KV_OK;
    }

    size_t written = 0U;
    auto rc = write_wal_record_fd(
        wal->fd, KV_WAL_OP_DEL, key, key_len, nullptr, 0U, KV_NO_EXPIRE, &written
    );
    if (rc != KV_OK)
    {
        return rc;
    }
    wal->bytes_written += written;
    wal->dirty = true;

    if (wal->fsync_policy == KV_FSYNC_ALWAYS)
    {
        return kv_wal_sync(wal);
    }
    return KV_OK;
}

enum KvStatus kv_wal_replay(kv_wal_t* wal, kv_dict_t* dict)
{
    if (wal == nullptr || dict == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (wal->fd < 0)
    {
        return KV_OK;
    }

    if (lseek(wal->fd, 0, SEEK_SET) < 0)
    {
        return KV_ERR_IO;
    }

    wal->replayed_records = 0U;
    wal->truncated_tail = false;

    off_t last_good_offset = 0;
    uint8_t* payload = nullptr;
    size_t payload_cap = 0U;
    bool truncated = false;
    enum KvStatus status = KV_OK;
    auto now_ms = kv_now_ms();

    for (;;)
    {
        uint8_t hdr[KV_WAL_HEADER_SIZE] = {};
        size_t got = 0U;
        if (read_exact_fd(wal->fd, hdr, KV_WAL_HEADER_SIZE, &got) < 0)
        {
            status = KV_ERR_IO;
            break;
        }
        if (got == 0U)
        {
            break;
        }
        if (got < KV_WAL_HEADER_SIZE)
        {
            truncated = true;
            break;
        }

        auto expected_crc = get_u32_le(hdr);
        auto op = hdr[4];
        auto key_len = (size_t)get_u32_le(hdr + 5);
        auto val_len = (size_t)get_u32_le(hdr + 9);
        auto expire_at_ms = (int64_t)get_u64_le(hdr + 13);

        bool op_valid = (op == (uint8_t)KV_WAL_OP_SET)
            || (op == (uint8_t)KV_WAL_OP_DEL && val_len == 0U);
        if (!op_valid || key_len > KV_MAX_KEY_LEN || val_len > KV_MAX_VAL_LEN)
        {
            truncated = true;
            break;
        }

        auto payload_len = key_len + val_len;
        if (payload_len > payload_cap)
        {
            uint8_t* grown = realloc(payload, payload_len);
            if (grown == nullptr)
            {
                status = KV_ERR_OOM;
                break;
            }
            payload = grown;
            payload_cap = payload_len;
        }

        if (payload_len > 0U)
        {
            size_t payload_got = 0U;
            if (read_exact_fd(wal->fd, payload, payload_len, &payload_got) < 0)
            {
                status = KV_ERR_IO;
                break;
            }
            if (payload_got < payload_len)
            {
                truncated = true;
                break;
            }
        }

        uint32_t crc = 0xFFFF'FFFFU;
        crc = crc32_update(crc, hdr + 4, KV_WAL_HEADER_SIZE - 4U);
        if (payload_len > 0U)
        {
            crc = crc32_update(crc, payload, payload_len);
        }
        if (~crc != expected_crc)
        {
            truncated = true;
            break;
        }

        auto key_ptr = key_len > 0U ? (const char*)payload : "";
        auto val_ptr = val_len > 0U ? (const char*)(payload + key_len) : "";

        if (op == (uint8_t)KV_WAL_OP_SET)
        {
            if (expire_at_ms == KV_NO_EXPIRE || expire_at_ms > now_ms)
            {
                auto set_rc = kv_dict_set(dict, key_ptr, key_len, val_ptr, val_len, expire_at_ms);
                if (set_rc != KV_OK)
                {
                    status = set_rc;
                    break;
                }
            }
            else
            {
                (void)kv_dict_del(dict, key_ptr, key_len);
            }
        }
        else
        {
            (void)kv_dict_del(dict, key_ptr, key_len);
        }

        last_good_offset += (off_t)(KV_WAL_HEADER_SIZE + payload_len);
        wal->replayed_records++;
    }

    free(payload);
    if (status != KV_OK)
    {
        return status;
    }

    if (truncated)
    {
        if (ftruncate(wal->fd, last_good_offset) < 0)
        {
            return KV_ERR_IO;
        }
        wal->truncated_tail = true;
    }
    if (lseek(wal->fd, last_good_offset, SEEK_SET) < 0)
    {
        return KV_ERR_IO;
    }
    wal->bytes_written = last_good_offset > 0 ? (uint64_t)last_good_offset : 0U;
    return KV_OK;
}

enum KvStatus kv_wal_sync(kv_wal_t* wal)
{
    if (wal == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (wal->fd < 0)
    {
        return KV_OK;
    }
    if (fdatasync(wal->fd) < 0)
    {
        return KV_ERR_IO;
    }
    wal->dirty = false;
    wal->last_sync_ms = kv_monotonic_ms();
    return KV_OK;
}

void kv_wal_maybe_sync(kv_wal_t* wal)
{
    if (wal == nullptr || wal->fd < 0 || !wal->dirty)
    {
        return;
    }
    if (wal->fsync_policy != KV_FSYNC_EVERYSEC)
    {
        return;
    }
    if ((kv_monotonic_ms() - wal->last_sync_ms) >= KV_WAL_EVERYSEC_MS)
    {
        (void)kv_wal_sync(wal);
    }
}

typedef struct wal_compact_ctx
{
    int tmp_fd;
    uint64_t bytes_written;
    enum KvStatus status;
} wal_compact_ctx_t;

static bool wal_compact_cb(
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms,
    void* raw_ctx
)
{
    auto ctx = (wal_compact_ctx_t*)raw_ctx;
    size_t written = 0U;
    auto rc = write_wal_record_fd(
        ctx->tmp_fd, KV_WAL_OP_SET, key, key_len, val, val_len, expire_at_ms, &written
    );
    if (rc != KV_OK)
    {
        ctx->status = rc;
        return false;
    }
    ctx->bytes_written += written;
    return true;
}

enum KvStatus kv_wal_compact(kv_wal_t* wal, const kv_dict_t* dict)
{
    if (wal == nullptr || dict == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (wal->fd < 0 || wal->path == nullptr)
    {
        return KV_OK;
    }

    auto pid = (long)getpid();
    auto needed = snprintf(nullptr, 0U, "%s.tmp.%ld", wal->path, pid);
    if (needed < 0)
    {
        return KV_ERR_IO;
    }
    char* tmp_path = malloc((size_t)needed + 1U);
    if (tmp_path == nullptr)
    {
        return KV_ERR_OOM;
    }
    (void)snprintf(tmp_path, (size_t)needed + 1U, "%s.tmp.%ld", wal->path, pid);

    auto tmp_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (tmp_fd < 0)
    {
        free(tmp_path);
        return KV_ERR_IO;
    }

    wal_compact_ctx_t ctx = {
        .tmp_fd = tmp_fd,
        .bytes_written = 0U,
        .status = KV_OK,
    };
    (void)kv_dict_foreach(dict, wal_compact_cb, &ctx);

    if (ctx.status != KV_OK)
    {
        close(tmp_fd);
        (void)unlink(tmp_path);
        free(tmp_path);
        return ctx.status;
    }

    if (fsync(tmp_fd) < 0)
    {
        close(tmp_fd);
        (void)unlink(tmp_path);
        free(tmp_path);
        return KV_ERR_IO;
    }
    if (close(tmp_fd) < 0)
    {
        (void)unlink(tmp_path);
        free(tmp_path);
        return KV_ERR_IO;
    }

    if (rename(tmp_path, wal->path) < 0)
    {
        (void)unlink(tmp_path);
        free(tmp_path);
        return KV_ERR_IO;
    }
    free(tmp_path);

    fsync_parent_dir(wal->path);

    auto new_fd = open(wal->path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (new_fd < 0)
    {
        return KV_ERR_IO;
    }
    if (lseek(new_fd, 0, SEEK_END) < 0)
    {
        close(new_fd);
        return KV_ERR_IO;
    }

    close(wal->fd);
    wal->fd = new_fd;
    wal->bytes_written = ctx.bytes_written;
    wal->dirty = false;
    wal->last_sync_ms = kv_monotonic_ms();
    return KV_OK;
}

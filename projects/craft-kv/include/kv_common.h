#ifndef CRAFT_KV_COMMON_H
#define CRAFT_KV_COMMON_H

#include <stddef.h>
#include <stdint.h>

static constexpr uint16_t KV_DEFAULT_PORT = 6379U;
static constexpr size_t KV_MAX_KEY_LEN = 65'536U;
static constexpr size_t KV_MAX_VAL_LEN = 16'777'216U;
static constexpr size_t KV_MAX_INLINE_LEN = 65'536U;
static constexpr size_t KV_MAX_ARGS = 1'024U;
static constexpr int64_t KV_NO_EXPIRE = 0;
static constexpr uint32_t KV_TIMER_TICK_MS = 100U;
static constexpr size_t KV_ACTIVE_EXPIRE_SAMPLES = 20U;

static_assert(sizeof(uint32_t) == 4);
static_assert(sizeof(int64_t) == 8);

enum KvStatus : uint8_t
{
    KV_OK = 0,
    KV_ERR_OOM,
    KV_ERR_NOT_FOUND,
    KV_ERR_INVALID,
    KV_ERR_IO,
    KV_ERR_CORRUPT,
    KV_ERR_READONLY,
    KV_ERR_FULL,
};

enum KvFsyncPolicy : uint8_t
{
    KV_FSYNC_ALWAYS = 0,
    KV_FSYNC_EVERYSEC,
    KV_FSYNC_NO,
};

enum KvRole : uint8_t
{
    KV_ROLE_MASTER = 0,
    KV_ROLE_REPLICA,
};

typedef struct kv_slice
{
    const char* data;
    size_t len;
} kv_slice_t;

[[nodiscard]] int64_t kv_now_ms();
[[nodiscard]] int64_t kv_monotonic_ms();
[[nodiscard]] uint32_t kv_crc32(const uint8_t* data, size_t len);
[[nodiscard]] const char* kv_status_str(enum KvStatus status);

#endif // CRAFT_KV_COMMON_H

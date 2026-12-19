#ifndef CRAFT_KV_WAL_H
#define CRAFT_KV_WAL_H

#include "kv_dict.h"

static constexpr size_t KV_WAL_HEADER_SIZE = 21U;

enum KvWalOp : uint8_t
{
    KV_WAL_OP_SET = 1,
    KV_WAL_OP_DEL = 2,
};

typedef struct kv_wal
{
    int fd;
    char* path;
    enum KvFsyncPolicy fsync_policy;
    int64_t last_sync_ms;
    uint64_t bytes_written;
    uint64_t replayed_records;
    bool dirty;
    bool truncated_tail;
} kv_wal_t;

[[nodiscard]] enum KvStatus kv_wal_open(kv_wal_t* wal, const char* path, enum KvFsyncPolicy policy);
void kv_wal_close(kv_wal_t* wal);

[[nodiscard]] enum KvStatus kv_wal_append_set(
    kv_wal_t* wal,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms
);

[[nodiscard]] enum KvStatus kv_wal_append_del(kv_wal_t* wal, const char* key, size_t key_len);
[[nodiscard]] enum KvStatus kv_wal_replay(kv_wal_t * wal, kv_dict_t * dict);
[[nodiscard]] enum KvStatus kv_wal_sync(kv_wal_t* wal);
void kv_wal_maybe_sync(kv_wal_t* wal);
// Performs synchronous atomic WAL compaction (write temp file, fsync, rename, fsync dir).
// Briefly pauses the single-threaded event loop while rewriting live entries.
[[nodiscard]] enum KvStatus kv_wal_compact(kv_wal_t* wal, const kv_dict_t* dict);

#endif // CRAFT_KV_WAL_H
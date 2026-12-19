#ifndef CRAFT_KV_DICT_H
#define CRAFT_KV_DICT_H

#include "kv_common.h"

typedef struct kv_entry
{
    char* key;
    size_t key_len;
    char* val;
    size_t val_len;
    int64_t expire_at_ms;
    uint64_t hash;
    struct kv_entry* next;
} kv_entry_t;

typedef struct kv_htable
{
    kv_entry_t** buckets;
    size_t size;
    size_t mask;
    size_t used;
} kv_htable_t;

typedef struct kv_dict
{
    kv_htable_t ht[2];
    int64_t rehash_idx;
    uint64_t hash_seed;
    uint64_t hash_seed_k1;
    uint64_t expired_keys;
    uint64_t rng_state;
} kv_dict_t;

typedef bool (*kv_dict_iter_fn)(
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms,
    void* ctx
);

[[nodiscard]] enum KvStatus kv_dict_init(kv_dict_t* dict);
void kv_dict_destroy(kv_dict_t* dict);

[[nodiscard]] enum KvStatus kv_dict_set(
    kv_dict_t* dict,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms
);

[[nodiscard]] enum KvStatus kv_dict_get(
    kv_dict_t* dict,
    const char* key,
    size_t key_len,
    kv_slice_t* out_val
);

[[nodiscard]] bool kv_dict_del(kv_dict_t* dict, const char* key, size_t key_len);
[[nodiscard]] bool kv_dict_exists(kv_dict_t* dict, const char* key, size_t key_len);
[[nodiscard]] bool kv_dict_expire(kv_dict_t* dict, const char* key, size_t key_len, int64_t expire_at_ms);

// Returns -2 if missing/expired, -1 if persistent, or >= 0 remaining milliseconds.
[[nodiscard]] int64_t kv_dict_ttl_ms(kv_dict_t* dict, const char* key, size_t key_len);

size_t kv_dict_active_expire_cycle(kv_dict_t* dict, size_t max_samples);
[[nodiscard]] size_t kv_dict_count(const kv_dict_t* dict);
[[nodiscard]] bool kv_dict_is_rehashing(const kv_dict_t* dict);
bool kv_dict_foreach(const kv_dict_t* dict, kv_dict_iter_fn fn, void* ctx);

#endif // CRAFT_KV_DICT_H
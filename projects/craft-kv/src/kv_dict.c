#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kv_dict.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

constexpr size_t KV_DICT_INITIAL_SIZE = 16U;
constexpr size_t KV_DICT_MAX_EMPTY_FACTOR = 10U;
constexpr size_t KV_DICT_MAX_EXPIRE_ROUNDS = 16U;

int64_t kv_now_ms()
{
    struct timespec ts = {};
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1'000 + (int64_t)(ts.tv_nsec / 1'000'000L);
}

int64_t kv_monotonic_ms()
{
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1'000 + (int64_t)(ts.tv_nsec / 1'000'000L);
}

const char* kv_status_str(enum KvStatus status)
{
    switch (status)
    {
    case KV_OK:
        return "OK";
    case KV_ERR_OOM:
        return "out of memory";
    case KV_ERR_NOT_FOUND:
        return "not found";
    case KV_ERR_INVALID:
        return "invalid argument";
    case KV_ERR_IO:
        return "I/O error";
    case KV_ERR_CORRUPT:
        return "corrupt data";
    case KV_ERR_READONLY:
        return "read-only replica";
    case KV_ERR_FULL:
        return "capacity limit reached";
    }
    return "unknown status";
}

[[nodiscard]] static uint64_t splitmix64(uint64_t x)
{
    x += 0x9E37'79B9'7F4A'7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58'476D'1CE4'E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D0'49BB'1331'11EBULL;
    return x ^ (x >> 31);
}

[[nodiscard]] static uint64_t dict_rng_next(kv_dict_t* dict)
{
    auto x = dict->rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    dict->rng_state = x;
    return x * 0x2545'F491'4F6C'DD1DULL;
}

[[nodiscard]] static inline uint64_t rotl64(uint64_t x, unsigned b)
{
    return (x << b) | (x >> (64U - b));
}

static inline void sipround(uint64_t* v0, uint64_t* v1, uint64_t* v2, uint64_t* v3)
{
    *v0 += *v1;
    *v1 = rotl64(*v1, 13U);
    *v1 ^= *v0;
    *v0 = rotl64(*v0, 32U);
    *v2 += *v3;
    *v3 = rotl64(*v3, 16U);
    *v3 ^= *v2;
    *v0 += *v3;
    *v3 = rotl64(*v3, 21U);
    *v3 ^= *v0;
    *v2 += *v1;
    *v1 = rotl64(*v1, 17U);
    *v1 ^= *v2;
    *v2 = rotl64(*v2, 32U);
}

[[nodiscard]] static uint64_t load_u64_le(const uint8_t* p)
{
    return ((uint64_t)p[0])
        | ((uint64_t)p[1] << 8)
        | ((uint64_t)p[2] << 16)
        | ((uint64_t)p[3] << 24)
        | ((uint64_t)p[4] << 32)
        | ((uint64_t)p[5] << 40)
        | ((uint64_t)p[6] << 48)
        | ((uint64_t)p[7] << 56);
}

// SipHash-2-4 with 128-bit per-dict secret key to defend against HashDoS collisions.
[[nodiscard]] static uint64_t dict_hash_bytes(
    const char* key,
    size_t len,
    uint64_t k0,
    uint64_t k1
)
{
    uint64_t v0 = 0x736F'6D65'7073'6575ULL ^ k0;
    uint64_t v1 = 0x646F'7261'6E64'6F6DULL ^ k1;
    uint64_t v2 = 0x6C79'6765'6E65'7261ULL ^ k0;
    uint64_t v3 = 0x7465'6462'7974'6573ULL ^ k1;

    uint64_t b = ((uint64_t)(len & 0xFFU)) << 56;
    if (len > 0U && key != nullptr)
    {
        auto bytes = (const uint8_t*)key;
        auto blocks = len / 8U;
        for (size_t i = 0; i < blocks; ++i)
        {
            auto m = load_u64_le(bytes + i * 8U);
            v3 ^= m;
            sipround(&v0, &v1, &v2, &v3);
            sipround(&v0, &v1, &v2, &v3);
            v0 ^= m;
        }

        auto tail = bytes + blocks * 8U;
        auto left = len & 7U;
        switch (left)
        {
        case 7U:
            b |= ((uint64_t)tail[6]) << 48;
            [[fallthrough]];
        case 6U:
            b |= ((uint64_t)tail[5]) << 40;
            [[fallthrough]];
        case 5U:
            b |= ((uint64_t)tail[4]) << 32;
            [[fallthrough]];
        case 4U:
            b |= ((uint64_t)tail[3]) << 24;
            [[fallthrough]];
        case 3U:
            b |= ((uint64_t)tail[2]) << 16;
            [[fallthrough]];
        case 2U:
            b |= ((uint64_t)tail[1]) << 8;
            [[fallthrough]];
        case 1U:
            b |= ((uint64_t)tail[0]);
            break;
        default:
            break;
        }
    }

    v3 ^= b;
    sipround(&v0, &v1, &v2, &v3);
    sipround(&v0, &v1, &v2, &v3);
    v0 ^= b;

    v2 ^= 0xFFU;
    sipround(&v0, &v1, &v2, &v3);
    sipround(&v0, &v1, &v2, &v3);
    sipround(&v0, &v1, &v2, &v3);
    sipround(&v0, &v1, &v2, &v3);

    return v0 ^ v1 ^ v2 ^ v3;
}

[[nodiscard]] static bool entry_is_expired(const kv_entry_t* entry, int64_t now_ms)
{
    return entry->expire_at_ms != KV_NO_EXPIRE && now_ms >= entry->expire_at_ms;
}

[[nodiscard]] static char* dup_bytes(const char* src, size_t len)
{
    char* copy = malloc(len + 1U);
    if (copy == nullptr)
    {
        return nullptr;
    }
    if (len > 0 && src != nullptr)
    {
        memcpy(copy, src, len);
    }
    copy[len] = '\0';
    return copy;
}

static void free_entry(kv_entry_t* entry)
{
    if (entry == nullptr)
    {
        return;
    }
    free(entry->key);
    free(entry->val);
    free(entry);
}

static void free_htable(kv_htable_t* ht)
{
    if (ht->buckets == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < ht->size; ++i)
    {
        auto cur = ht->buckets[i];
        while (cur != nullptr)
        {
            auto next = cur->next;
            free_entry(cur);
            cur = next;
        }
    }
    free((void*)ht->buckets);
    *ht = (kv_htable_t)
    {
    };
}

[[nodiscard]] static enum KvStatus alloc_htable(kv_htable_t* ht, size_t size)
{
    kv_entry_t** buckets = (kv_entry_t**)calloc(size, sizeof(kv_entry_t*));
    if (buckets == nullptr)
    {
        return KV_ERR_OOM;
    }
    ht->buckets = buckets;
    ht->size = size;
    ht->mask = size - 1U;
    ht->used = 0U;
    return KV_OK;
}

static void dict_rehash_step(kv_dict_t* dict, size_t max_buckets)
{
    if (dict->rehash_idx < 0)
    {
        return;
    }

    auto empty_visits = max_buckets * KV_DICT_MAX_EMPTY_FACTOR;
    while (max_buckets > 0U && dict->ht[0].used > 0U)
    {
        if ((size_t)dict->rehash_idx >= dict->ht[0].size)
        {
            break;
        }
        auto cur = dict->ht[0].buckets[dict->rehash_idx];
        if (cur == nullptr)
        {
            dict->rehash_idx++;
            if (empty_visits == 0U)
            {
                return;
            }
            empty_visits--;
            continue;
        }

        while (cur != nullptr)
        {
            auto next = cur->next;
            auto dest_idx = cur->hash & dict->ht[1].mask;
            cur->next = dict->ht[1].buckets[dest_idx];
            dict->ht[1].buckets[dest_idx] = cur;
            dict->ht[0].used--;
            dict->ht[1].used++;
            cur = next;
        }
        dict->ht[0].buckets[dict->rehash_idx] = nullptr;
        dict->rehash_idx++;
        max_buckets--;
    }

    if (dict->ht[0].used == 0U)
    {
        free((void*)dict->ht[0].buckets);
        dict->ht[0] = dict->ht[1];
        dict->ht[1] = (kv_htable_t)
        {
        };
        dict->rehash_idx = -1;
    }
}

[[nodiscard]] static enum KvStatus dict_maybe_expand(kv_dict_t* dict)
{
    if (dict->rehash_idx >= 0)
    {
        return KV_OK;
    }
    if (dict->ht[0].size == 0U)
    {
        return alloc_htable(&dict->ht[0], KV_DICT_INITIAL_SIZE);
    }
    if (dict->ht[0].used < dict->ht[0].size)
    {
        return KV_OK;
    }
    if (dict->ht[0].size > (SIZE_MAX / 2U))
    {
        return KV_ERR_FULL;
    }

    auto new_size = dict->ht[0].size * 2U;
    auto rc = alloc_htable(&dict->ht[1], new_size);
    if (rc != KV_OK)
    {
        return rc;
    }
    dict->rehash_idx = 0;
    return KV_OK;
}

static void dict_maybe_shrink(kv_dict_t* dict)
{
    if (dict->rehash_idx >= 0)
    {
        return;
    }
    if (dict->ht[0].size <= KV_DICT_INITIAL_SIZE)
    {
        return;
    }
    if (dict->ht[0].used * 10U >= dict->ht[0].size)
    {
        return;
    }

    size_t target = KV_DICT_INITIAL_SIZE;
    while (target < dict->ht[0].used * 2U && target < dict->ht[0].size)
    {
        target *= 2U;
    }
    if (target >= dict->ht[0].size)
    {
        return;
    }
    if (alloc_htable(&dict->ht[1], target) == KV_OK)
    {
        dict->rehash_idx = 0;
    }
}

typedef struct entry_loc
{
    kv_entry_t* entry;
    kv_entry_t** prev_link;
    size_t table_idx;
} entry_loc_t;

[[nodiscard]] static bool dict_locate(
    kv_dict_t* dict,
    const char* key,
    size_t key_len,
    uint64_t hash,
    entry_loc_t* out_loc
)
{
    auto max_table = dict->rehash_idx >= 0 ? 2U : 1U;
    for (size_t t = 0; t < max_table; ++t)
    {
        auto ht = &dict->ht[t];
        if (ht->size == 0U || ht->buckets == nullptr)
        {
            continue;
        }
        auto idx = hash & ht->mask;
        auto link = &ht->buckets[idx];
        while (*link != nullptr)
        {
            auto cur = *link;
            if (cur->hash == hash && cur->key_len == key_len
                && (key_len == 0U || memcmp(cur->key, key, key_len) == 0))
            {
                out_loc->entry = cur;
                out_loc->prev_link = link;
                out_loc->table_idx = t;
                return true;
            }
            link = &cur->next;
        }
    }
    return false;
}

static void dict_unlink_loc(kv_dict_t* dict, const entry_loc_t* loc)
{
    *loc->prev_link = loc->entry->next;
    dict->ht[loc->table_idx].used--;
    free_entry(loc->entry);
}

enum KvStatus kv_dict_init(kv_dict_t* dict)
{
    if (dict == nullptr)
    {
        return KV_ERR_INVALID;
    }
    *dict = (kv_dict_t)
    {
    };
    dict->rehash_idx = -1;

    uint64_t seeds[2] = {};
    size_t filled = 0U;
    while (filled < sizeof(seeds))
    {
        auto n = getrandom(((uint8_t*)seeds) + filled, sizeof(seeds) - filled, GRND_NONBLOCK);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }
        if (n == 0)
        {
            break;
        }
        filled += (size_t)n;
    }
    if (filled < sizeof(seeds))
    {
        // Fallback when getrandom() is unavailable or would block early in boot.
        auto seed_in = (uint64_t)kv_monotonic_ms() ^ ((uint64_t)kv_now_ms() << 17)
                 ^ (uint64_t)(uintptr_t)dict^ ((uint64_t)(uintptr_t) & seeds << 3)
            ^ ((uint64_t)getpid() << 32);
        seeds[0] = splitmix64(seed_in);
        seeds[1] = splitmix64(seeds[0] ^ 0x9E37'79B9'7F4A'7C15ULL);
    }

    dict->hash_seed = seeds[0];
    dict->hash_seed_k1 = seeds[1];
    dict->rng_state = splitmix64(dict->hash_seed ^ dict->hash_seed_k1 ^ 0xA5A5'5A5A'1234'5678ULL);
    if (dict->rng_state == 0U)
    {
        dict->rng_state = 0xCAFE'BABE'DEAD'BEEFULL;
    }

    return alloc_htable(&dict->ht[0], KV_DICT_INITIAL_SIZE);
}

void kv_dict_destroy(kv_dict_t* dict)
{
    if (dict == nullptr)
    {
        return;
    }
    free_htable(&dict->ht[0]);
    free_htable(&dict->ht[1]);
    dict->rehash_idx = -1;
}

enum KvStatus kv_dict_set(
    kv_dict_t* dict,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms
)
{
    if (dict == nullptr || (key == nullptr && key_len > 0U)
        || (val == nullptr && val_len > 0U)
        || key_len > KV_MAX_KEY_LEN || val_len > KV_MAX_VAL_LEN)
    {
        return KV_ERR_INVALID;
    }

    if (dict->rehash_idx >= 0)
    {
        dict_rehash_step(dict, 1U);
    }

    auto hash = dict_hash_bytes(key, key_len, dict->hash_seed, dict->hash_seed_k1);
    entry_loc_t loc = {};
    if (dict_locate(dict, key, key_len, hash, &loc))
    {
        auto new_val = dup_bytes(val, val_len);
        if (new_val == nullptr)
        {
            return KV_ERR_OOM;
        }
        free(loc.entry->val);
        loc.entry->val = new_val;
        loc.entry->val_len = val_len;
        loc.entry->expire_at_ms = expire_at_ms;
        return KV_OK;
    }

    auto exp_rc = dict_maybe_expand(dict);
    if (exp_rc != KV_OK && dict->ht[0].size == 0U)
    {
        return exp_rc;
    }

    kv_entry_t* entry = calloc(1U, sizeof(kv_entry_t));
    if (entry == nullptr)
    {
        return KV_ERR_OOM;
    }
    entry->key = dup_bytes(key, key_len);
    entry->val = dup_bytes(val, val_len);
    if (entry->key == nullptr || entry->val == nullptr)
    {
        free_entry(entry);
        return KV_ERR_OOM;
    }
    entry->key_len = key_len;
    entry->val_len = val_len;
    entry->expire_at_ms = expire_at_ms;
    entry->hash = hash;

    auto target = dict->rehash_idx >= 0 ? &dict->ht[1] : &dict->ht[0];
    auto idx = hash & target->mask;
    entry->next = target->buckets[idx];
    target->buckets[idx] = entry;
    target->used++;
    return KV_OK;
}

enum KvStatus kv_dict_get(
    kv_dict_t* dict,
    const char* key,
    size_t key_len,
    kv_slice_t* out_val
)
{
    if (dict == nullptr || (key == nullptr && key_len > 0U))
    {
        return KV_ERR_INVALID;
    }
    if (dict->rehash_idx >= 0)
    {
        dict_rehash_step(dict, 1U);
    }

    auto hash = dict_hash_bytes(key, key_len, dict->hash_seed, dict->hash_seed_k1);
    entry_loc_t loc = {};
    if (!dict_locate(dict, key, key_len, hash, &loc))
    {
        return KV_ERR_NOT_FOUND;
    }

    if (entry_is_expired(loc.entry, kv_now_ms()))
    {
        dict_unlink_loc(dict, &loc);
        dict->expired_keys++;
        dict_maybe_shrink(dict);
        return KV_ERR_NOT_FOUND;
    }

    if (out_val != nullptr)
    {
        out_val->data = loc.entry->val;
        out_val->len = loc.entry->val_len;
    }
    return KV_OK;
}

bool kv_dict_del(kv_dict_t* dict, const char* key, size_t key_len)
{
    if (dict == nullptr || (key == nullptr && key_len > 0U))
    {
        return false;
    }
    if (dict->rehash_idx >= 0)
    {
        dict_rehash_step(dict, 1U);
    }

    auto hash = dict_hash_bytes(key, key_len, dict->hash_seed, dict->hash_seed_k1);
    entry_loc_t loc = {};
    if (!dict_locate(dict, key, key_len, hash, &loc))
    {
        return false;
    }

    auto was_expired = entry_is_expired(loc.entry, kv_now_ms());
    dict_unlink_loc(dict, &loc);
    if (was_expired)
    {
        dict->expired_keys++;
    }
    dict_maybe_shrink(dict);
    return !was_expired;
}

bool kv_dict_exists(kv_dict_t* dict, const char* key, size_t key_len)
{
    return kv_dict_get(dict, key, key_len, nullptr) == KV_OK;
}

bool kv_dict_expire(kv_dict_t* dict, const char* key, size_t key_len, int64_t expire_at_ms)
{
    if (dict == nullptr || (key == nullptr && key_len > 0U))
    {
        return false;
    }
    if (dict->rehash_idx >= 0)
    {
        dict_rehash_step(dict, 1U);
    }

    auto hash = dict_hash_bytes(key, key_len, dict->hash_seed, dict->hash_seed_k1);
    entry_loc_t loc = {};
    if (!dict_locate(dict, key, key_len, hash, &loc))
    {
        return false;
    }

    auto now = kv_now_ms();
    if (entry_is_expired(loc.entry, now))
    {
        dict_unlink_loc(dict, &loc);
        dict->expired_keys++;
        dict_maybe_shrink(dict);
        return false;
    }

    loc.entry->expire_at_ms = expire_at_ms;
    return true;
}

int64_t kv_dict_ttl_ms(kv_dict_t* dict, const char* key, size_t key_len)
{
    if (dict == nullptr || (key == nullptr && key_len > 0U))
    {
        return -2;
    }
    if (dict->rehash_idx >= 0)
    {
        dict_rehash_step(dict, 1U);
    }

    auto hash = dict_hash_bytes(key, key_len, dict->hash_seed, dict->hash_seed_k1);
    entry_loc_t loc = {};
    if (!dict_locate(dict, key, key_len, hash, &loc))
    {
        return -2;
    }

    auto now = kv_now_ms();
    if (entry_is_expired(loc.entry, now))
    {
        dict_unlink_loc(dict, &loc);
        dict->expired_keys++;
        dict_maybe_shrink(dict);
        return -2;
    }
    if (loc.entry->expire_at_ms == KV_NO_EXPIRE)
    {
        return -1;
    }
    auto rem = loc.entry->expire_at_ms - now;
    return rem > 0 ? rem : 0;
}

size_t kv_dict_active_expire_cycle(kv_dict_t* dict, size_t max_samples)
{
    if (dict == nullptr || max_samples == 0U)
    {
        return 0U;
    }
    if (dict->rehash_idx >= 0)
    {
        dict_rehash_step(dict, 4U);
    }

    auto now = kv_now_ms();
    size_t total_expired = 0U;

    for (size_t round = 0; round < KV_DICT_MAX_EXPIRE_ROUNDS; ++round)
    {
        if (kv_dict_count(dict) == 0U)
        {
            break;
        }

        size_t sampled = 0U;
        size_t expired_round = 0U;
        auto max_probes = max_samples * 4U;

        for (size_t probe = 0; probe < max_probes && sampled < max_samples; ++probe)
        {
            kv_htable_t* ht = nullptr;
            size_t bucket_idx = 0U;
            if (dict->rehash_idx >= 0 && dict->ht[1].used > 0U)
            {
                auto u0 = dict->ht[0].used;
                auto u1 = dict->ht[1].used;
                auto start0 = dict->rehash_idx > 0 ? (size_t)dict->rehash_idx : 0U;
                bool pick_ht0 = (u0 > 0U && start0 < dict->ht[0].size
                    && (dict_rng_next(dict) % (u0 + u1)) < u0);
                if (pick_ht0)
                {
                    ht = &dict->ht[0];
                    bucket_idx = start0 + (size_t)(dict_rng_next(dict) % (ht->size - start0));
                }
                else
                {
                    ht = &dict->ht[1];
                    bucket_idx = (size_t)(dict_rng_next(dict) & ht->mask);
                }
            }
            else if (dict->ht[0].used > 0U)
            {
                ht = &dict->ht[0];
                auto start0 = (dict->rehash_idx > 0) ? (size_t)dict->rehash_idx : 0U;
                if (start0 >= ht->size)
                {
                    break;
                }
                bucket_idx = start0 + (size_t)(dict_rng_next(dict) % (ht->size - start0));
            }
            else
            {
                break;
            }

            auto link = &ht->buckets[bucket_idx];
            while (*link != nullptr && sampled < max_samples)
            {
                auto cur = *link;
                sampled++;
                if (entry_is_expired(cur, now))
                {
                    *link = cur->next;
                    ht->used--;
                    free_entry(cur);
                    dict->expired_keys++;
                    expired_round++;
                    total_expired++;
                }
                else
                {
                    link = &cur->next;
                }
            }
        }

        if (sampled == 0U || expired_round * 4U <= sampled)
        {
            break;
        }
    }

    if (dict->rehash_idx >= 0 && dict->ht[0].used == 0U)
    {
        dict_rehash_step(dict, 1U);
    }
    if (total_expired > 0U)
    {
        dict_maybe_shrink(dict);
    }
    return total_expired;
}

size_t kv_dict_count(const kv_dict_t* dict)
{
    if (dict == nullptr)
    {
        return 0U;
    }
    return dict->ht[0].used + dict->ht[1].used;
}

bool kv_dict_is_rehashing(const kv_dict_t* dict)
{
    return dict != nullptr && dict->rehash_idx >= 0;
}

bool kv_dict_foreach(const kv_dict_t* dict, kv_dict_iter_fn fn, void* ctx)
{
    if (dict == nullptr || fn == nullptr)
    {
        return false;
    }

    auto now = kv_now_ms();
    auto max_table = dict->rehash_idx >= 0 ? 2U : 1U;
    for (size_t t = 0; t < max_table; ++t)
    {
        auto const ht = &dict->ht[t];
        if (ht->buckets == nullptr || ht->size == 0U)
        {
            continue;
        }
        size_t start = (t == 0U && dict->rehash_idx > 0) ? (size_t)dict->rehash_idx : 0U;
        for (size_t i = start; i < ht->size; ++i)
        {
            for (auto cur = ht->buckets[i]; cur != nullptr; cur = cur->next)
            {
                if (entry_is_expired(cur, now))
                {
                    continue;
                }
                if (!fn(cur->key, cur->key_len, cur->val, cur->val_len, cur->expire_at_ms, ctx))
                {
                    return false;
                }
            }
        }
    }
    return true;
}
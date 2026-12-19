#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "mempool.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static constexpr uint32_t SLAB_MAGIC = 0x53'4C'41'42U; // "SLAB"
static constexpr uint32_t SLOT_MAGIC = 0x43'52'46'54U; // "CRFT"
static constexpr uint32_t LARGE_MAGIC = 0x4C'52'47'45U; // "LRGE"
static constexpr uint8_t FREE_POISON_BYTE = 0xFEU;
static constexpr size_t GUARD_REDZONE_STRIDE = 16;
static constexpr size_t DEFAULT_PAGE_SIZE = 4'096;

static constexpr size_t CLASS_SIZES[CRAFT_MEMPOOL_NUM_CLASSES] = {
    16, 32, 64, 128, 256, 512, 1'024, 2'048, 4'096,
};

enum slot_state : uint8_t
{
    SLOT_FREE = 0xA5U,
    SLOT_IN_USE = 0x5AU,
};

enum slot_kind : uint8_t
{
    SLOT_KIND_SLAB = 1U,
    SLOT_KIND_LARGE = 2U,
};

/*
 * Intrusive freelist link embedded inside the first 8 bytes of a free slot's
 * user payload area (zero extra per-object overhead when free).
 */
typedef struct free_node
{
    struct free_node* next;
} free_node_t;

/*
 * 16-byte aligned header placed immediately before every returned user pointer.
 * Enables strict O(1) free dispatch for both slab slots and large mmap blocks,
 * plus instant magic and double-free verification.
 */
typedef struct slot_header
{
    alignas(max_align_t) void* owner; // slab_t* or large_block_t*
    uint32_t magic;
    uint16_t req_size; // exact requested bytes for slab slots (0..4096)
    uint8_t state; // SLOT_FREE or SLOT_IN_USE
    uint8_t kind; // SLOT_KIND_SLAB or SLOT_KIND_LARGE
} slot_header_t;

/*
 * Cache-line aligned metadata header at offset 0 of every 64 KiB mmap slab.
 */
typedef struct slab
{
    alignas(CRAFT_MEMPOOL_CACHE_LINE) struct slab* prev;
    struct slab* next;
    free_node_t* free_list;
    size_t mapped_size;
    uint32_t class_idx;
    uint32_t capacity;
    uint32_t in_use;
    uint32_t slot_stride;
    uint32_t magic;
} slab_t;

/*
 * Metadata header placed at offset 0 of every direct-mmap large allocation.
 * Followed directly by slot_header_t, then user payload (+ optional canary).
 */
typedef struct large_block
{
    alignas(max_align_t) struct large_block* prev;
    struct large_block* next;
    size_t requested_size;
    size_t mapped_size;
    uint32_t magic;
} large_block_t;

/*
 * Per-size-class segregated cache maintaining three O(1) doubly-linked lists:
 *   partial: 0 < in_use < capacity  (preferred allocation source)
 *   empty:   in_use == 0            (reused before mmap; released by shrink())
 *   full:    in_use == capacity     (never scanned during alloc)
 */
typedef struct slab_cache
{
    alignas(CRAFT_MEMPOOL_CACHE_LINE) size_t class_size;
    size_t slot_stride;
    slab_t* partial;
    slab_t* empty;
    slab_t* full;
    size_t slab_count;
} slab_cache_t;

struct craft_mempool
{
    slab_cache_t caches[CRAFT_MEMPOOL_NUM_CLASSES];
    large_block_t* large_list;
    craft_mempool_stats_t stats;
    craft_mempool_err_handler_t err_handler;
    size_t page_size;
    size_t slab_size;
    size_t pool_mapped_size;
    bool enable_guard;
};

static_assert(sizeof(free_node_t) <= CRAFT_MEMPOOL_MIN_CLASS_SIZE);
static_assert(alignof(free_node_t) <= alignof(max_align_t));
static_assert(sizeof(slot_header_t) % alignof(max_align_t) == 0);
static_assert(alignof(slot_header_t) >= alignof(max_align_t));
static_assert(sizeof(slab_t) == CRAFT_MEMPOOL_CACHE_LINE);
static_assert(sizeof(slab_t) % alignof(max_align_t) == 0);
static_assert(alignof(slab_cache_t) == CRAFT_MEMPOOL_CACHE_LINE);
static_assert(sizeof(large_block_t) % alignof(max_align_t) == 0);
static_assert(GUARD_REDZONE_STRIDE >= sizeof(uint64_t));
static_assert(alignof(max_align_t) <= GUARD_REDZONE_STRIDE);
static_assert(GUARD_REDZONE_STRIDE % alignof(max_align_t) == 0);
static_assert((CRAFT_MEMPOOL_SLAB_SIZE & (CRAFT_MEMPOOL_SLAB_SIZE - 1)) == 0);
static_assert((CRAFT_MEMPOOL_CACHE_LINE & (CRAFT_MEMPOOL_CACHE_LINE - 1)) == 0);

static inline size_t align_up(size_t n, size_t align)
{
    return (n + align - 1) & ~(align - 1);
}

static size_t query_page_size()
{
    const long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0)
    {
        return DEFAULT_PAGE_SIZE;
    }
    auto const page_size = (size_t)ps;
    if ((page_size & (page_size - 1)) != 0)
    {
        return DEFAULT_PAGE_SIZE;
    }
    return page_size;
}

static void* os_mmap_anon(size_t len)
{
    void* mem = mmap(
        nullptr,
        len,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0);
    if (mem == MAP_FAILED)
    {
        return nullptr;
    }
    return mem;
}

/*
 * O(1) branch-minimal mapping from requested size (0..4096) to class index (0..8):
 *   0: 0..16, 1: 17..32, 2: 33..64, ..., 8: 2049..4096.
 */
static inline size_t size_to_class(size_t size)
{
    if (size <= CRAFT_MEMPOOL_MIN_CLASS_SIZE)
    {
        return 0;
    }
    size_t v = (size - 1) >> 4;
    size_t idx = 1;
    if (v >= 16)
    {
        v >>= 4;
        idx += 4;
    }
    if (v >= 4)
    {
        v >>= 2;
        idx += 2;
    }
    if (v >= 2)
    {
        idx += 1;
    }
    return idx;
}

static void slab_list_push(slab_t** head, slab_t* slab)
{
    slab->prev = nullptr;
    slab->next = *head;
    if (*head != nullptr)
    {
        (*head)->prev = slab;
    }
    *head = slab;
}

static void slab_list_remove(slab_t** head, slab_t* slab)
{
    if (slab->prev != nullptr)
    {
        slab->prev->next = slab->next;
    }
    else
    {
        *head = slab->next;
    }
    if (slab->next != nullptr)
    {
        slab->next->prev = slab->prev;
    }
    slab->prev = nullptr;
    slab->next = nullptr;
}

static void large_list_push(large_block_t** head, large_block_t* blk)
{
    blk->prev = nullptr;
    blk->next = *head;
    if (*head != nullptr)
    {
        (*head)->prev = blk;
    }
    *head = blk;
}

static void large_list_remove(large_block_t** head, large_block_t* blk)
{
    if (blk->prev != nullptr)
    {
        blk->prev->next = blk->next;
    }
    else
    {
        *head = blk->next;
    }
    if (blk->next != nullptr)
    {
        blk->next->prev = blk->prev;
    }
    blk->prev = nullptr;
    blk->next = nullptr;
}

static void report_violation(
    const craft_mempool_t* pool,
    craft_mempool_err_t err,
    const void* ptr,
    const char* detail)
{
    if (pool != nullptr && pool->err_handler != nullptr)
    {
        pool->err_handler(err, ptr, detail);
        return;
    }
    fprintf(
        stderr,
        "[craft_mempool FATAL] err=%u ptr=%p: %s\n",
        (unsigned)err,
        ptr,
        detail);
    abort();
}

static void write_redzone_canary(void* user_ptr, size_t req_size)
{
    constexpr uint64_t canary = CRAFT_MEMPOOL_REDZONE_CANARY;
    auto dst = (uint8_t*)user_ptr + req_size;
    memcpy(dst, &canary, sizeof(canary));
}

static bool verify_redzone_canary(const void* user_ptr, size_t req_size, uint64_t* observed_out)
{
    uint64_t observed = 0;
    auto src = (const uint8_t*)user_ptr + req_size;
    memcpy(&observed, src, sizeof(observed));
    if (observed_out != nullptr)
    {
        *observed_out = observed;
    }
    return observed == CRAFT_MEMPOOL_REDZONE_CANARY;
}

static slab_t* slab_create(craft_mempool_t* pool, size_t class_idx)
{
    auto cache = &pool->caches[class_idx];
    auto raw = (uint8_t*)os_mmap_anon(pool->slab_size);
    if (raw == nullptr)
    {
        return nullptr;
    }

    auto slab = (slab_t*)raw;
    const size_t usable_bytes = pool->slab_size - sizeof(slab_t);
    const size_t capacity = usable_bytes / cache->slot_stride;
    if (capacity == 0)
    {
        if (munmap(raw, pool->slab_size) != 0)
        {
            fprintf(stderr, "[craft_mempool ERROR] munmap(%p, %zu) failed: %s\n",
                    (void*)raw, pool->slab_size, strerror(errno));
        }
        return nullptr;
    }

    slab->prev = nullptr;
    slab->next = nullptr;
    slab->free_list = nullptr;
    slab->mapped_size = pool->slab_size;
    slab->class_idx = (uint32_t)class_idx;
    slab->capacity = (uint32_t)capacity;
    slab->in_use = 0;
    slab->slot_stride = (uint32_t)cache->slot_stride;
    slab->magic = SLAB_MAGIC;

    /*
     * Build the intrusive freelist in reverse order so slot 0 sits at the head.
     * Sequential allocations then walk forward across cache lines linearly.
     */
    auto slots_base = raw + sizeof(slab_t);
    for (size_t i = capacity; i-- > 0;)
    {
        auto slot_addr = slots_base + i * cache->slot_stride;
        auto hdr = (slot_header_t*)slot_addr;
        hdr->owner = slab;
        hdr->magic = SLOT_MAGIC;
        hdr->req_size = 0;
        hdr->state = SLOT_FREE;
        hdr->kind = SLOT_KIND_SLAB;

        auto user_addr = slot_addr + sizeof(slot_header_t);
        if (pool->enable_guard && cache->class_size > sizeof(free_node_t))
        {
            memset(user_addr + sizeof(free_node_t), FREE_POISON_BYTE,
                   cache->class_size - sizeof(free_node_t));
        }
        auto node = (free_node_t*)user_addr;
        node->next = slab->free_list;
        slab->free_list = node;
    }

    cache->slab_count++;
    pool->stats.total_slabs++;
    pool->stats.total_bytes_mapped += slab->mapped_size;
    return slab;
}

static void* alloc_from_slab(craft_mempool_t* pool, size_t size)
{
    const size_t class_idx = size_to_class(size);
    auto cache = &pool->caches[class_idx];

    slab_t* slab = cache->partial;
    bool from_empty = false;

    if (slab == nullptr)
    {
        if (cache->empty != nullptr)
        {
            slab = cache->empty;
            slab_list_remove(&cache->empty, slab);
            from_empty = true;
        }
        else
        {
            slab = slab_create(pool, class_idx);
            if (slab == nullptr)
            {
                return nullptr;
            }
            from_empty = true;
        }
    }

    auto node = slab->free_list;
    if (node == nullptr)
    {
        return nullptr;
    }
    slab->free_list = node->next;
    slab->in_use++;

    if (from_empty)
    {
        if (slab->in_use == slab->capacity)
        {
            slab_list_push(&cache->full, slab);
        }
        else
        {
            slab_list_push(&cache->partial, slab);
        }
    }
    else if (slab->in_use == slab->capacity)
    {
        slab_list_remove(&cache->partial, slab);
        slab_list_push(&cache->full, slab);
    }

    auto user_ptr = (void*)node;
    if (pool->enable_guard && cache->class_size > sizeof(free_node_t))
    {
        auto const payload = (const uint8_t*)user_ptr;
        for (size_t i = sizeof(free_node_t); i < cache->class_size; i++)
        {
            if (payload[i] != FREE_POISON_BYTE)
            {
                char msg[128] = {};
                snprintf(
                    msg,
                    sizeof(msg),
                    "use-after-free write detected at offset %zu: "
                    "expected=0x%02x observed=0x%02x",
                    i,
                    (unsigned)FREE_POISON_BYTE,
                    (unsigned)payload[i]);
                report_violation(pool, CRAFT_MEMPOOL_ERR_UAF_POISON_CORRUPTED,
                                 user_ptr, msg);
                break;
            }
        }
    }

    auto hdr = (slot_header_t*)((uint8_t*)user_ptr - sizeof(slot_header_t));
    hdr->req_size = (uint16_t)size;
    hdr->state = SLOT_IN_USE;

    if (pool->enable_guard)
    {
        write_redzone_canary(user_ptr, size);
    }

    pool->stats.active_allocs++;
    pool->stats.bytes_in_use += size;
    if (pool->stats.bytes_in_use > pool->stats.peak_bytes_in_use)
    {
        pool->stats.peak_bytes_in_use = pool->stats.bytes_in_use;
    }

    return user_ptr;
}

static void* alloc_large(craft_mempool_t* pool, size_t size)
{
    const size_t guard_bytes = pool->enable_guard ? sizeof(uint64_t) : 0;
    const size_t overhead = sizeof(large_block_t) + sizeof(slot_header_t) + guard_bytes;

    if (size > SIZE_MAX - overhead - pool->page_size)
    {
        return nullptr;
    }

    const size_t mapped_size = align_up(overhead + size, pool->page_size);
    auto raw = (uint8_t*)os_mmap_anon(mapped_size);
    if (raw == nullptr)
    {
        return nullptr;
    }

    auto blk = (large_block_t*)raw;
    blk->prev = nullptr;
    blk->next = nullptr;
    blk->requested_size = size;
    blk->mapped_size = mapped_size;
    blk->magic = LARGE_MAGIC;

    auto hdr = (slot_header_t*)(raw + sizeof(large_block_t));
    hdr->owner = blk;
    hdr->magic = SLOT_MAGIC;
    hdr->req_size = 0;
    hdr->state = SLOT_IN_USE;
    hdr->kind = SLOT_KIND_LARGE;

    auto user_ptr = (void*)(raw + sizeof(large_block_t) + sizeof(slot_header_t));
    if (pool->enable_guard)
    {
        write_redzone_canary(user_ptr, size);
    }

    large_list_push(&pool->large_list, blk);

    pool->stats.active_allocs++;
    pool->stats.large_allocs++;
    pool->stats.total_bytes_mapped += mapped_size;
    pool->stats.bytes_in_use += size;
    if (pool->stats.bytes_in_use > pool->stats.peak_bytes_in_use)
    {
        pool->stats.peak_bytes_in_use = pool->stats.bytes_in_use;
    }

    return user_ptr;
}

craft_mempool_t* craft_mempool_create(bool enable_guard)
{
    const size_t page_size = query_page_size();
    const size_t pool_mapped_size = align_up(sizeof(craft_mempool_t), page_size);
    auto pool = (craft_mempool_t*)os_mmap_anon(pool_mapped_size);
    if (pool == nullptr)
    {
        return nullptr;
    }

    pool->large_list = nullptr;
    pool->stats = (craft_mempool_stats_t)
    {
    };
    pool->err_handler = nullptr;
    pool->page_size = page_size;
    pool->slab_size = align_up(CRAFT_MEMPOOL_SLAB_SIZE, page_size);
    pool->pool_mapped_size = pool_mapped_size;
    pool->enable_guard = enable_guard;

    const size_t guard_extra = enable_guard ? GUARD_REDZONE_STRIDE : 0;
    for (size_t i = 0; i < CRAFT_MEMPOOL_NUM_CLASSES; i++)
    {
        auto cache = &pool->caches[i];
        cache->class_size = CLASS_SIZES[i];
        cache->slot_stride = sizeof(slot_header_t) + CLASS_SIZES[i] + guard_extra;
        cache->partial = nullptr;
        cache->empty = nullptr;
        cache->full = nullptr;
        cache->slab_count = 0;
    }

    return pool;
}

static void unmap_slab_list(slab_t* head)
{
    slab_t* cur = head;
    while (cur != nullptr)
    {
        slab_t* next = cur->next;
        const size_t len = cur->mapped_size;
        if (munmap(cur, len) != 0)
        {
            fprintf(stderr, "[craft_mempool ERROR] munmap(%p, %zu) failed: %s\n",
                    (void*)cur, len, strerror(errno));
        }
        cur = next;
    }
}

void craft_mempool_destroy(craft_mempool_t* pool)
{
    if (pool == nullptr)
    {
        return;
    }

    for (size_t i = 0; i < CRAFT_MEMPOOL_NUM_CLASSES; i++)
    {
        auto cache = &pool->caches[i];
        unmap_slab_list(cache->partial);
        unmap_slab_list(cache->empty);
        unmap_slab_list(cache->full);
    }

    large_block_t* blk = pool->large_list;
    while (blk != nullptr)
    {
        large_block_t* next = blk->next;
        const size_t len = blk->mapped_size;
        if (munmap(blk, len) != 0)
        {
            fprintf(stderr, "[craft_mempool ERROR] munmap(%p, %zu) failed: %s\n",
                    (void*)blk, len, strerror(errno));
        }
        blk = next;
    }

    const size_t pool_len = pool->pool_mapped_size;
    if (munmap(pool, pool_len) != 0)
    {
        fprintf(stderr, "[craft_mempool ERROR] munmap(%p, %zu) failed: %s\n",
                (void*)pool, pool_len, strerror(errno));
    }
}

void* craft_mempool_alloc(craft_mempool_t* pool, size_t size)
{
    if (pool == nullptr)
    {
        return nullptr;
    }
    if (size <= CRAFT_MEMPOOL_MAX_SMALL_SIZE)
    {
        return alloc_from_slab(pool, size);
    }
    return alloc_large(pool, size);
}

void* craft_mempool_calloc(craft_mempool_t* pool, size_t nmemb, size_t size)
{
    if (pool == nullptr)
    {
        return nullptr;
    }
    if (nmemb != 0 && size > SIZE_MAX / nmemb)
    {
        return nullptr;
    }
    const size_t total = nmemb * size;
    auto ptr = craft_mempool_alloc(pool, total);
    if (ptr != nullptr && total > 0)
    {
        memset(ptr, 0, total);
    }
    return ptr;
}

void craft_mempool_free(craft_mempool_t* pool, void* ptr)
{
    if (pool == nullptr || ptr == nullptr)
    {
        return;
    }

    auto hdr = (slot_header_t*)((uint8_t*)ptr - sizeof(slot_header_t));
    if (hdr->magic != SLOT_MAGIC)
    {
        report_violation(
            pool,
            CRAFT_MEMPOOL_ERR_INVALID_MAGIC,
            ptr,
            "corrupted slot header or foreign pointer");
        return;
    }

    if (hdr->state != SLOT_IN_USE)
    {
        report_violation(
            pool,
            CRAFT_MEMPOOL_ERR_DOUBLE_FREE,
            ptr,
            "double-free detected on already freed slot");
        return;
    }

    if (hdr->kind == SLOT_KIND_SLAB)
    {
        auto slab = (slab_t*)hdr->owner;
        if (slab == nullptr || slab->magic != SLAB_MAGIC || slab->class_idx >= CRAFT_MEMPOOL_NUM_CLASSES)
        {
            report_violation(
                pool,
                CRAFT_MEMPOOL_ERR_INVALID_MAGIC,
                ptr,
                "corrupted owner slab metadata");
            return;
        }

        auto cache = &pool->caches[slab->class_idx];
        const size_t req_size = hdr->req_size;
        if (req_size > cache->class_size)
        {
            report_violation(
                pool,
                CRAFT_MEMPOOL_ERR_INVALID_MAGIC,
                ptr,
                "corrupted requested size exceeds slab class size");
            return;
        }

        if (pool->enable_guard)
        {
            uint64_t observed = 0;
            if (!verify_redzone_canary(ptr, req_size, &observed))
            {
                char msg[128] = {};
                snprintf(
                    msg,
                    sizeof(msg),
                    "buffer overflow detected: redzone canary expected=0x%016" PRIx64
                    " observed=0x%016" PRIx64,
                    CRAFT_MEMPOOL_REDZONE_CANARY,
                    observed);
                report_violation(pool, CRAFT_MEMPOOL_ERR_REDZONE_CORRUPTED, ptr, msg);
                // Quarantine the corrupted slot if the handler returns instead of aborting.
                return;
            }
        }

        const bool was_full = (slab->in_use == slab->capacity);

        hdr->state = SLOT_FREE;
        if (pool->enable_guard)
        {
            memset(ptr, FREE_POISON_BYTE, cache->class_size);
        }

        auto node = (free_node_t*)ptr;
        node->next = slab->free_list;
        slab->free_list = node;
        slab->in_use--;

        if (was_full)
        {
            slab_list_remove(&cache->full, slab);
            if (slab->in_use == 0)
            {
                slab_list_push(&cache->empty, slab);
            }
            else
            {
                slab_list_push(&cache->partial, slab);
            }
        }
        else if (slab->in_use == 0)
        {
            slab_list_remove(&cache->partial, slab);
            slab_list_push(&cache->empty, slab);
        }

        pool->stats.active_allocs--;
        pool->stats.bytes_in_use -= req_size;
        return;
    }

    if (hdr->kind == SLOT_KIND_LARGE)
    {
        auto blk = (large_block_t*)hdr->owner;
        if (blk == nullptr || blk->magic != LARGE_MAGIC)
        {
            report_violation(
                pool,
                CRAFT_MEMPOOL_ERR_INVALID_MAGIC,
                ptr,
                "corrupted large allocation metadata");
            return;
        }

        const size_t req_size = blk->requested_size;
        const size_t mapped_size = blk->mapped_size;

        if (pool->enable_guard)
        {
            uint64_t observed = 0;
            if (!verify_redzone_canary(ptr, req_size, &observed))
            {
                char msg[128] = {};
                snprintf(
                    msg,
                    sizeof(msg),
                    "large buffer overflow detected: redzone canary expected=0x%016" PRIx64
                    " observed=0x%016" PRIx64,
                    CRAFT_MEMPOOL_REDZONE_CANARY,
                    observed);
                report_violation(pool, CRAFT_MEMPOOL_ERR_REDZONE_CORRUPTED, ptr, msg);
                // Quarantine the corrupted large block if the handler returns.
                return;
            }
        }

        hdr->state = SLOT_FREE;
        large_list_remove(&pool->large_list, blk);

        if (munmap(blk, mapped_size) != 0)
        {
            const int saved_errno = errno;
            large_list_push(&pool->large_list, blk);
            hdr->state = SLOT_IN_USE;
            fprintf(stderr, "[craft_mempool ERROR] munmap(%p, %zu) failed: %s\n",
                    (void*)blk, mapped_size, strerror(saved_errno));
            return;
        }

        pool->stats.active_allocs--;
        pool->stats.large_allocs--;
        pool->stats.bytes_in_use -= req_size;
        pool->stats.total_bytes_mapped -= mapped_size;
        return;
    }

    report_violation(
        pool,
        CRAFT_MEMPOOL_ERR_INVALID_MAGIC,
        ptr,
        "unknown slot kind in header");
}

size_t craft_mempool_shrink(craft_mempool_t* pool)
{
    if (pool == nullptr)
    {
        return 0;
    }

    size_t bytes_reclaimed = 0;
    for (size_t i = 0; i < CRAFT_MEMPOOL_NUM_CLASSES; i++)
    {
        auto cache = &pool->caches[i];
        slab_t* cur = cache->empty;
        cache->empty = nullptr;
        slab_t* failed_list = nullptr;
        while (cur != nullptr)
        {
            slab_t* next = cur->next;
            const size_t len = cur->mapped_size;
            if (munmap(cur, len) != 0)
            {
                fprintf(stderr, "[craft_mempool ERROR] shrink munmap(%p, %zu) failed: %s\n",
                        (void*)cur, len, strerror(errno));
                slab_list_push(&failed_list, cur);
                cur = next;
                continue;
            }
            bytes_reclaimed += len;
            cache->slab_count--;
            pool->stats.total_slabs--;
            pool->stats.total_bytes_mapped -= len;
            cur = next;
        }
        cache->empty = failed_list;
    }

    return bytes_reclaimed;
}

craft_mempool_stats_t craft_mempool_stats(const craft_mempool_t* pool)
{
    if (pool == nullptr)
    {
        return (craft_mempool_stats_t)
        {
        };
    }
    return pool->stats;
}

void craft_mempool_set_err_handler(
    craft_mempool_t* pool,
    craft_mempool_err_handler_t handler)
{
    if (pool == nullptr)
    {
        return;
    }
    pool->err_handler = handler;
}
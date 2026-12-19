#ifndef CRAFT_MEMPOOL_H
#define CRAFT_MEMPOOL_H

#include <stddef.h>
#include <stdint.h>

static constexpr size_t CRAFT_MEMPOOL_NUM_CLASSES = 9;
static constexpr size_t CRAFT_MEMPOOL_MIN_CLASS_SIZE = 16;
static constexpr size_t CRAFT_MEMPOOL_MAX_SMALL_SIZE = 4'096;
static constexpr size_t CRAFT_MEMPOOL_SLAB_SIZE = 65'536;
static constexpr size_t CRAFT_MEMPOOL_CACHE_LINE = 64;
static constexpr uint64_t CRAFT_MEMPOOL_REDZONE_CANARY = 0xDE'AD'BE'EF'CA'FE'BA'BEULL;

enum craft_mempool_err : uint8_t
{
    CRAFT_MEMPOOL_OK = 0,
    CRAFT_MEMPOOL_ERR_INVALID_MAGIC = 1,
    CRAFT_MEMPOOL_ERR_DOUBLE_FREE = 2,
    CRAFT_MEMPOOL_ERR_REDZONE_CORRUPTED = 3,
    CRAFT_MEMPOOL_ERR_UAF_POISON_CORRUPTED = 4,
};

typedef enum craft_mempool_err craft_mempool_err_t;

typedef struct craft_mempool craft_mempool_t;

typedef struct craft_mempool_stats
{
    size_t total_slabs;
    size_t active_allocs;
    size_t total_bytes_mapped;
    size_t bytes_in_use;
    size_t large_allocs;
    size_t peak_bytes_in_use;
} craft_mempool_stats_t;

typedef void (*craft_mempool_err_handler_t)(
    craft_mempool_err_t err,
    const void* ptr,
    const char* detail);

/**
 * Create a new multi-size-class slab memory pool backed directly by mmap.
 *
 * The pool is single-threaded (not thread-safe).
 *
 * When enable_guard is true, each allocation appends a trailing 64-bit redzone
 * canary immediately after the requested payload, detects double-free, poisons
 * freed payloads with 0xFE, and detects use-after-free writes to bytes
 * 8..class_size-1 on reallocation. Bytes 0..7 store the intrusive freelist
 * `next` pointer while free, so UAF reads and writes to bytes 0..7 are
 * inherent limits of the intrusive freelist design.
 */
[[nodiscard]] craft_mempool_t* craft_mempool_create(bool enable_guard);

/**
 * Destroy the memory pool and munmap all slabs, tracked large allocations,
 * and the pool control block itself. Passing nullptr is a safe no-op.
 */
void craft_mempool_destroy(craft_mempool_t* pool);

/**
 * Allocate at least `size` bytes aligned to `alignof(max_align_t)`.
 * Requests <= CRAFT_MEMPOOL_MAX_SMALL_SIZE (4096 B) are served in O(1) from
 * segregated 64 KiB slabs; larger requests fall back to direct anonymous mmap.
 */
[[nodiscard]] void* craft_mempool_alloc(craft_mempool_t* pool, size_t size);

/**
 * Allocate zero-initialized memory for an array of `nmemb` elements of `size`
 * bytes each, with integer overflow protection.
 */
[[nodiscard]] void* craft_mempool_calloc(craft_mempool_t* pool, size_t nmemb, size_t size);

/**
 * Return an allocation to the pool in strict O(1).
 * Passing nullptr is a safe no-op; any non-null pointer must have been returned
 * by a prior allocation from the same pool. Detects invalid headers,
 * double-free, and (when guard mode is enabled) trailing redzone canary
 * corruption. If a non-aborting error handler returns after redzone corruption,
 * the corrupted slot is quarantined rather than returned to the freelist or
 * unmapped.
 */
void craft_mempool_free(craft_mempool_t* pool, void* ptr);

/**
 * Release all completely empty slabs back to the Linux kernel via munmap.
 * Returns the total number of bytes reclaimed.
 */
size_t craft_mempool_shrink(craft_mempool_t* pool);

/**
 * Return a snapshot of pool utilization statistics.
 * `total_bytes_mapped` tracks active slab and large-allocation mappings and
 * excludes the pool control block itself.
 * Returns zero-initialized stats if pool is nullptr.
 */
craft_mempool_stats_t craft_mempool_stats(const craft_mempool_t* pool);

/**
 * Install an optional violation handler for guard/integrity errors.
 * Passing nullptr restores the default handler (prints diagnostics to stderr
 * and calls abort()).
 */
void craft_mempool_set_err_handler(
    craft_mempool_t* pool,
    craft_mempool_err_handler_t handler);

#endif // CRAFT_MEMPOOL_H
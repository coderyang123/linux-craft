#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "mempool.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void check_fail(const char* expr, int line)
{
    fprintf(stderr, "[FAIL] %s:%d: check failed: %s\n", __FILE__, line, expr);
    abort();
}

#define CHECK(expr)                       \
    do {                                  \
        if (!(expr)) {                    \
            check_fail(#expr, __LINE__);  \
        }                                 \
    } while (false)

static constexpr size_t STRESS_SLOTS = 4'096;
static constexpr size_t STRESS_OPS = 40'000;
static constexpr size_t BENCH_BATCH = 2'048;
static constexpr size_t BENCH_ROUNDS = 200;
static constexpr size_t BENCH_WARMUP_ROUNDS = 20;
static constexpr uint64_t NS_PER_SEC = 1'000'000'000ULL;

typedef struct err_capture
{
    size_t count;
    craft_mempool_err_t last_err;
    const void* last_ptr;
} err_capture_t;

static err_capture_t g_err_capture = {};

static void test_err_handler(
    craft_mempool_err_t err,
    const void* ptr,
    [[maybe_unused]] const char* detail)
{
    g_err_capture.count++;
    g_err_capture.last_err = err;
    g_err_capture.last_ptr = ptr;
}

static uint64_t xorshift64(uint64_t* state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static uint64_t monotonic_ns()
{
    struct timespec ts = {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    {
        return 0;
    }
    return (uint64_t)ts.tv_sec * NS_PER_SEC + (uint64_t)ts.tv_nsec;
}

static size_t read_self_rss_kib()
{
    FILE* fp = fopen("/proc/self/statm", "r");
    if (fp == nullptr)
    {
        return 0;
    }
    unsigned long total_pages = 0;
    unsigned long resident_pages = 0;
    const int parsed = fscanf(fp, "%lu %lu", &total_pages, &resident_pages);
    fclose(fp);
    if (parsed != 2)
    {
        return 0;
    }
    const long ps = sysconf(_SC_PAGESIZE);
    const size_t page_size = (ps > 0) ? (size_t)ps : 4'096;
    return ((size_t)resident_pages * page_size) / 1'024;
}

static void test_null_and_edge_cases()
{
    printf("[TEST] null and edge cases...\n");

    craft_mempool_destroy(nullptr);
    craft_mempool_free(nullptr, nullptr);
    CHECK(craft_mempool_shrink(nullptr) == 0);
    CHECK(craft_mempool_alloc(nullptr, 64) == nullptr);
    CHECK(craft_mempool_calloc(nullptr, 4, 16) == nullptr);

    auto const empty_stats = craft_mempool_stats(nullptr);
    CHECK(empty_stats.total_slabs == 0);
    CHECK(empty_stats.active_allocs == 0);
    CHECK(empty_stats.total_bytes_mapped == 0);

    auto pool = craft_mempool_create(true);
    CHECK(pool != nullptr);

    // Freeing nullptr is a safe no-op
    craft_mempool_free(pool, nullptr);

    // Zero-size allocation returns a valid aligned, freeable pointer
    auto p0 = craft_mempool_alloc(pool, 0);
    CHECK(p0 != nullptr);
    CHECK(((uintptr_t)p0 % alignof(max_align_t)) == 0);
    auto st = craft_mempool_stats(pool);
    CHECK(st.active_allocs == 1);
    CHECK(st.bytes_in_use == 0);
    craft_mempool_free(pool, p0);

    // calloc with zero nmemb or zero size returns valid aligned, freeable pointers
    auto cz1 = craft_mempool_calloc(pool, 0, 128);
    CHECK(cz1 != nullptr);
    CHECK(((uintptr_t)cz1 % alignof(max_align_t)) == 0);
    auto cz2 = craft_mempool_calloc(pool, 128, 0);
    CHECK(cz2 != nullptr);
    CHECK(((uintptr_t)cz2 % alignof(max_align_t)) == 0);
    st = craft_mempool_stats(pool);
    CHECK(st.active_allocs == 2);
    CHECK(st.bytes_in_use == 0);
    craft_mempool_free(pool, cz1);
    craft_mempool_free(pool, cz2);

    // calloc integer overflow must return nullptr cleanly
    CHECK(craft_mempool_calloc(pool, SIZE_MAX / 2 + 1, 4) == nullptr);
    CHECK(craft_mempool_alloc(pool, SIZE_MAX) == nullptr);

    // set_err_handler(nullptr, ...) is a no-op and resetting to nullptr is safe
    craft_mempool_set_err_handler(nullptr, test_err_handler);
    craft_mempool_set_err_handler(pool, test_err_handler);
    craft_mempool_set_err_handler(pool, nullptr);

    st = craft_mempool_stats(pool);
    CHECK(st.active_allocs == 0);
    CHECK(st.bytes_in_use == 0);

    craft_mempool_destroy(pool);
}

static void test_all_size_classes()
{
    printf("[TEST] all size classes (1B .. 4096B)...\n");

    static constexpr size_t test_sizes[] = {
        1, 7, 15, 16,
        17, 24, 31, 32,
        33, 48, 63, 64,
        65, 96, 127, 128,
        129, 200, 255, 256,
        257, 400, 511, 512,
        513, 800, 1'023, 1'024,
        1'025, 1'500, 2'047, 2'048,
        2'049, 3'000, 4'095, 4'096,
    };
    static constexpr size_t count = sizeof(test_sizes) / sizeof(test_sizes[0]);

    for (size_t mode = 0; mode < 2; mode++)
    {
        const bool guarded = (mode == 1);
        auto pool = craft_mempool_create(guarded);
        CHECK(pool != nullptr);

        void* ptrs[count] = {};
        size_t expected_bytes = 0;

        for (size_t i = 0; i < count; i++)
        {
            const size_t sz = test_sizes[i];
            ptrs[i] = craft_mempool_alloc(pool, sz);
            CHECK(ptrs[i] != nullptr);
            CHECK(((uintptr_t)ptrs[i] % alignof(max_align_t)) == 0);
            memset(ptrs[i], (int)(0x20U + (i & 0x7FU)), sz);
            expected_bytes += sz;
        }

        auto const mid = craft_mempool_stats(pool);
        CHECK(mid.active_allocs == count);
        CHECK(mid.bytes_in_use == expected_bytes);
        CHECK(mid.peak_bytes_in_use == expected_bytes);
        CHECK(mid.large_allocs == 0);
        CHECK(mid.total_slabs == CRAFT_MEMPOOL_NUM_CLASSES);

        // Verify no allocation overwrote another allocation
        for (size_t i = 0; i < count; i++)
        {
            auto const bytes = (const uint8_t*)ptrs[i];
            auto const expected_val = (uint8_t)(0x20U + (i & 0x7FU));
            for (size_t b = 0; b < test_sizes[i]; b++)
            {
                CHECK(bytes[b] == expected_val);
            }
            craft_mempool_free(pool, ptrs[i]);
        }

        auto const end = craft_mempool_stats(pool);
        CHECK(end.active_allocs == 0);
        CHECK(end.bytes_in_use == 0);
        CHECK(end.peak_bytes_in_use == expected_bytes);

        craft_mempool_destroy(pool);
    }
}

static void test_alignment()
{
    printf("[TEST] alignment invariant (alignof(max_align_t) == %zu)...\n", alignof(max_align_t));

    auto pool = craft_mempool_create(true);
    CHECK(pool != nullptr);

    for (size_t sz = 0; sz <= 8'192; sz += 13)
    {
        auto p = craft_mempool_alloc(pool, sz);
        CHECK(p != nullptr);
        CHECK(((uintptr_t)p % alignof(max_align_t)) == 0);
        craft_mempool_free(pool, p);
    }

    craft_mempool_destroy(pool);
}

static void test_calloc_zeroing()
{
    printf("[TEST] calloc zero initialization (dirty slot reuse)...\n");

    for (size_t mode = 0; mode < 2; mode++)
    {
        const bool guarded = (mode == 1);
        auto pool = craft_mempool_create(guarded);
        CHECK(pool != nullptr);

        // Allocate and dirty slots across small and large sizes
        auto dirty_small = (uint8_t*)craft_mempool_alloc(pool, 97);
        CHECK(dirty_small != nullptr);
        memset(dirty_small, 0xAB, 97);
        craft_mempool_free(pool, dirty_small);

        // Reuse the exact same LIFO slot via calloc and verify every byte is zero
        auto clean_small = (uint8_t*)craft_mempool_calloc(pool, 1, 97);
        CHECK(clean_small != nullptr);
        for (size_t i = 0; i < 97; i++)
        {
            CHECK(clean_small[i] == 0);
        }
        craft_mempool_free(pool, clean_small);

        // Large calloc
        auto clean_large = (uint8_t*)craft_mempool_calloc(pool, 64, 256);
        CHECK(clean_large != nullptr);
        for (size_t i = 0; i < 64 * 256; i++)
        {
            CHECK(clean_large[i] == 0);
        }
        craft_mempool_free(pool, clean_large);

        craft_mempool_destroy(pool);
    }
}

static void test_large_allocations()
{
    printf("[TEST] large allocations (> 4096B direct mmap fallback)...\n");

    static constexpr size_t large_sizes[] = {
        4'097,
        8'192,
        65'536,
        262'144,
        1'048'576,
    };
    static constexpr size_t count = sizeof(large_sizes) / sizeof(large_sizes[0]);

    auto pool = craft_mempool_create(true);
    CHECK(pool != nullptr);

    void* ptrs[count] = {};
    size_t expected_bytes = 0;

    for (size_t i = 0; i < count; i++)
    {
        ptrs[i] = craft_mempool_alloc(pool, large_sizes[i]);
        CHECK(ptrs[i] != nullptr);
        CHECK(((uintptr_t)ptrs[i] % alignof(max_align_t)) == 0);
        auto buf = (uint8_t*)ptrs[i];
        buf[0] = (uint8_t)(0x10U + i);
        buf[large_sizes[i] - 1] = (uint8_t)(0x90U + i);
        expected_bytes += large_sizes[i];
    }

    auto st = craft_mempool_stats(pool);
    CHECK(st.total_slabs == 0);
    CHECK(st.large_allocs == count);
    CHECK(st.active_allocs == count);
    CHECK(st.bytes_in_use == expected_bytes);
    CHECK(st.total_bytes_mapped >= expected_bytes);

    for (size_t i = 0; i < count; i++)
    {
        auto buf = (const uint8_t*)ptrs[i];
        CHECK(buf[0] == (uint8_t)(0x10U + i));
        CHECK(buf[large_sizes[i] - 1] == (uint8_t)(0x90U + i));
        craft_mempool_free(pool, ptrs[i]);
    }

    st = craft_mempool_stats(pool);
    CHECK(st.large_allocs == 0);
    CHECK(st.active_allocs == 0);
    CHECK(st.bytes_in_use == 0);
    CHECK(st.total_bytes_mapped == 0);

    craft_mempool_destroy(pool);
}

static void test_multi_slab_and_shrink()
{
    printf("[TEST] multi-slab full/partial/empty transitions & shrink()...\n");

    auto pool = craft_mempool_create(false);
    CHECK(pool != nullptr);

    // 4096B class fits 15 slots per 64 KiB slab; 50 allocs forces 4 slabs (3 full + 1 partial)
    static constexpr size_t n = 50;
    void* ptrs[n] = {};
    for (size_t i = 0; i < n; i++)
    {
        ptrs[i] = craft_mempool_alloc(pool, 4'096);
        CHECK(ptrs[i] != nullptr);
    }

    auto st = craft_mempool_stats(pool);
    CHECK(st.total_slabs >= 4);
    CHECK(st.active_allocs == n);
    CHECK(craft_mempool_shrink(pool) == 0);

    // Free all allocations; slabs move to empty list (not unmapped yet)
    for (size_t i = 0; i < n; i++)
    {
        craft_mempool_free(pool, ptrs[i]);
    }

    auto const before_shrink = craft_mempool_stats(pool);
    CHECK(before_shrink.active_allocs == 0);
    CHECK(before_shrink.total_slabs >= 4);
    CHECK(before_shrink.total_bytes_mapped > 0);

    // Shrink must unmap every empty slab back to the OS
    const size_t reclaimed = craft_mempool_shrink(pool);
    auto const after_shrink = craft_mempool_stats(pool);
    CHECK(reclaimed == before_shrink.total_bytes_mapped);
    CHECK(after_shrink.total_slabs == 0);
    CHECK(after_shrink.total_bytes_mapped == 0);

    // Subsequent allocation must still work cleanly after shrinking to zero
    auto fresh = craft_mempool_alloc(pool, 4'096);
    CHECK(fresh != nullptr);
    craft_mempool_free(pool, fresh);
    CHECK(craft_mempool_shrink(pool) > 0);

    // Strict full -> partial -> empty slab reuse without mapping extra slabs
    static constexpr size_t slots_per_4k_slab = 15;
    void* slab_ptrs[slots_per_4k_slab + 1] = {};
    for (size_t i = 0; i < slots_per_4k_slab; i++)
    {
        slab_ptrs[i] = craft_mempool_alloc(pool, 4'096);
        CHECK(slab_ptrs[i] != nullptr);
    }
    st = craft_mempool_stats(pool);
    CHECK(st.total_slabs == 1);

    // Overflowing into a second slab gives 1 full + 1 partial
    slab_ptrs[slots_per_4k_slab] = craft_mempool_alloc(pool, 4'096);
    CHECK(slab_ptrs[slots_per_4k_slab] != nullptr);
    st = craft_mempool_stats(pool);
    CHECK(st.total_slabs == 2);

    // Freeing from the full slab moves it full -> partial; realloc reuses it
    craft_mempool_free(pool, slab_ptrs[0]);
    slab_ptrs[0] = craft_mempool_alloc(pool, 4'096);
    CHECK(slab_ptrs[0] != nullptr);
    st = craft_mempool_stats(pool);
    CHECK(st.total_slabs == 2);

    // Freeing all slots moves both slabs to empty; realloc reuses without mmap
    for (size_t i = 0; i < slots_per_4k_slab + 1; i++)
    {
        craft_mempool_free(pool, slab_ptrs[i]);
    }
    st = craft_mempool_stats(pool);
    CHECK(st.active_allocs == 0);
    CHECK(st.total_slabs == 2);

    for (size_t i = 0; i < slots_per_4k_slab + 1; i++)
    {
        slab_ptrs[i] = craft_mempool_alloc(pool, 4'096);
        CHECK(slab_ptrs[i] != nullptr);
    }
    st = craft_mempool_stats(pool);
    CHECK(st.total_slabs == 2);

    for (size_t i = 0; i < slots_per_4k_slab + 1; i++)
    {
        craft_mempool_free(pool, slab_ptrs[i]);
    }
    CHECK(craft_mempool_shrink(pool) == 2 * CRAFT_MEMPOOL_SLAB_SIZE);
    CHECK(craft_mempool_stats(pool).total_slabs == 0);

    craft_mempool_destroy(pool);
}

typedef struct stress_entry
{
    void* ptr;
    size_t size;
    uint8_t tag;
} stress_entry_t;

static void test_stress_shuffle()
{
    printf("[TEST] stress alloc/free shuffle (%zu ops across %zu slots)...\n",
           STRESS_OPS, STRESS_SLOTS);

    auto pool = craft_mempool_create(true);
    CHECK(pool != nullptr);

    stress_entry_t entries[STRESS_SLOTS] = {};
    uint64_t rng = 0xC230'1234'5678'9ABFULL;
    size_t live = 0;

    for (size_t op = 0; op < STRESS_OPS; op++)
    {
        const size_t idx = (size_t)(xorshift64(&rng) % STRESS_SLOTS);
        if (entries[idx].ptr != nullptr)
        {
            auto const buf = (const uint8_t*)entries[idx].ptr;
            const size_t sz = entries[idx].size;
            const uint8_t tag = entries[idx].tag;
            for (size_t b = 0; b < sz; b++)
            {
                CHECK(buf[b] == tag);
            }
            craft_mempool_free(pool, entries[idx].ptr);
            entries[idx] = (stress_entry_t){};
            live--;
        }
        else
        {
            const uint64_t r = xorshift64(&rng);
            size_t sz = 0;
            if ((r % 100) < 3)
            {
                // 3% large allocations (4097 .. 20480 bytes)
                sz = 4'097 + (size_t)(r % 16'384);
            }
            else
            {
                // 97% small slab allocations (1 .. 4096 bytes)
                sz = 1 + (size_t)(r % CRAFT_MEMPOOL_MAX_SMALL_SIZE);
            }
            auto p = craft_mempool_alloc(pool, sz);
            CHECK(p != nullptr);
            CHECK(((uintptr_t)p % alignof(max_align_t)) == 0);
            auto const tag = (uint8_t)((op & 0xFEU) | 1U);
            memset(p, tag, sz);
            entries[idx] = (stress_entry_t){.ptr = p, .size = sz, .tag = tag};
            live++;
        }

        if ((op % 5'000) == 0)
        {
            (void)craft_mempool_shrink(pool);
        }
    }

    CHECK(craft_mempool_stats(pool).active_allocs == live);

    for (size_t i = 0; i < STRESS_SLOTS; i++)
    {
        if (entries[i].ptr != nullptr)
        {
            auto const buf = (const uint8_t*)entries[i].ptr;
            const size_t sz = entries[i].size;
            const uint8_t tag = entries[i].tag;
            for (size_t b = 0; b < sz; b++)
            {
                CHECK(buf[b] == tag);
            }
            craft_mempool_free(pool, entries[i].ptr);
            entries[i] = (stress_entry_t){};
        }
    }

    auto const end = craft_mempool_stats(pool);
    CHECK(end.active_allocs == 0);
    CHECK(end.bytes_in_use == 0);
    CHECK(end.large_allocs == 0);

    (void)craft_mempool_shrink(pool);
    auto const shrunk = craft_mempool_stats(pool);
    CHECK(shrunk.total_slabs == 0);
    CHECK(shrunk.total_bytes_mapped == 0);

    craft_mempool_destroy(pool);
}

static void test_guard_double_free_and_overflow()
{
    printf("[TEST] guard mode: invalid magic, quarantine, UAF poison & overflow...\n");

    auto pool = craft_mempool_create(true);
    CHECK(pool != nullptr);
    craft_mempool_set_err_handler(pool, test_err_handler);

    // 1. Foreign pointer / invalid header magic detection
    g_err_capture = (err_capture_t){};
    alignas(max_align_t) uint8_t fake_buf[64] = {};
    void* foreign_ptr = fake_buf + 32;
    craft_mempool_free(pool, foreign_ptr);
    CHECK(g_err_capture.count == 1);
    CHECK(g_err_capture.last_err == CRAFT_MEMPOOL_ERR_INVALID_MAGIC);
    CHECK(g_err_capture.last_ptr == foreign_ptr);

    // 2. 1-byte off-by-one overflow on non-power-of-two request (20B in 32B class)
    //    and quarantine verification when non-aborting handler returns
    g_err_capture = (err_capture_t){};
    auto p1 = (uint8_t*)craft_mempool_alloc(pool, 20);
    CHECK(p1 != nullptr);
    p1[20] = 0xFF; // 1 byte past requested size!
    auto const before_q1 = craft_mempool_stats(pool);
    craft_mempool_free(pool, p1);
    auto const after_q1 = craft_mempool_stats(pool);
    CHECK(g_err_capture.count == 1);
    CHECK(g_err_capture.last_err == CRAFT_MEMPOOL_ERR_REDZONE_CORRUPTED);
    CHECK(g_err_capture.last_ptr == p1);
    CHECK(after_q1.active_allocs == before_q1.active_allocs);
    CHECK(after_q1.bytes_in_use == before_q1.bytes_in_use);
    CHECK(craft_mempool_shrink(pool) == 0);
    auto p1_next = (uint8_t*)craft_mempool_alloc(pool, 20);
    CHECK(p1_next != nullptr && p1_next != p1);
    craft_mempool_free(pool, p1_next);

    // 3. 1-byte overflow on exact class-boundary request (64B in 64B class)
    g_err_capture = (err_capture_t){};
    auto p2 = (uint8_t*)craft_mempool_alloc(pool, 64);
    CHECK(p2 != nullptr);
    p2[64] = 0xAA; // hits trailing redzone
    craft_mempool_free(pool, p2);
    CHECK(g_err_capture.count == 1);
    CHECK(g_err_capture.last_err == CRAFT_MEMPOOL_ERR_REDZONE_CORRUPTED);
    CHECK(g_err_capture.last_ptr == p2);

    // 4. alloc(0) redzone overflow detection (p[0] hits canary)
    g_err_capture = (err_capture_t){};
    auto p0 = (uint8_t*)craft_mempool_alloc(pool, 0);
    CHECK(p0 != nullptr);
    p0[0] = 0xCC;
    craft_mempool_free(pool, p0);
    CHECK(g_err_capture.count == 1);
    CHECK(g_err_capture.last_err == CRAFT_MEMPOOL_ERR_REDZONE_CORRUPTED);
    CHECK(g_err_capture.last_ptr == p0);

    // 5. Double-free detection on slab slot
    g_err_capture = (err_capture_t){};
    auto p3 = craft_mempool_alloc(pool, 128);
    CHECK(p3 != nullptr);
    craft_mempool_free(pool, p3);
    CHECK(g_err_capture.count == 0);
    craft_mempool_free(pool, p3);
    CHECK(g_err_capture.count == 1);
    CHECK(g_err_capture.last_err == CRAFT_MEMPOOL_ERR_DOUBLE_FREE);
    CHECK(g_err_capture.last_ptr == p3);

    // 6. Use-after-free write detection on bytes [8..class_size)
    g_err_capture = (err_capture_t){};
    auto p_uaf = (uint8_t*)craft_mempool_alloc(pool, 256);
    CHECK(p_uaf != nullptr);
    craft_mempool_free(pool, p_uaf);
    p_uaf[8] = 0x33;
    auto p_reused = (uint8_t*)craft_mempool_alloc(pool, 256);
    CHECK(p_reused == p_uaf);
    CHECK(g_err_capture.count == 1);
    CHECK(g_err_capture.last_err == CRAFT_MEMPOOL_ERR_UAF_POISON_CORRUPTED);
    CHECK(g_err_capture.last_ptr == p_uaf);
    craft_mempool_free(pool, p_reused);
    g_err_capture = (err_capture_t){};
    auto p_clean = (uint8_t*)craft_mempool_alloc(pool, 256);
    CHECK(p_clean == p_uaf);
    CHECK(g_err_capture.count == 0);
    craft_mempool_free(pool, p_clean);

    // 7. Forged hdr->req_size exceeding slab class size must be rejected
    static_assert(sizeof(void*) == 8 && alignof(max_align_t) == 16);
    g_err_capture = (err_capture_t){};
    auto p_req = (uint8_t*)craft_mempool_alloc(pool, 32);
    CHECK(p_req != nullptr);
    const uint16_t forged_req_size = 4'096;
    memcpy(p_req - 4, &forged_req_size, sizeof(forged_req_size));
    auto const before_forged = craft_mempool_stats(pool);
    craft_mempool_free(pool, p_req);
    auto const after_forged = craft_mempool_stats(pool);
    CHECK(g_err_capture.count == 1);
    CHECK(g_err_capture.last_err == CRAFT_MEMPOOL_ERR_INVALID_MAGIC);
    CHECK(g_err_capture.last_ptr == p_req);
    CHECK(after_forged.active_allocs == before_forged.active_allocs);

    // 8. Overflow detection and quarantine on large mmap allocation (5000B)
    g_err_capture = (err_capture_t){};
    auto p4 = (uint8_t*)craft_mempool_alloc(pool, 5'000);
    CHECK(p4 != nullptr);
    p4[5'000] = 0x42;
    auto const before_large = craft_mempool_stats(pool);
    craft_mempool_free(pool, p4);
    auto const after_large = craft_mempool_stats(pool);
    CHECK(g_err_capture.count == 1);
    CHECK(g_err_capture.last_err == CRAFT_MEMPOOL_ERR_REDZONE_CORRUPTED);
    CHECK(g_err_capture.last_ptr == p4);
    CHECK(after_large.active_allocs == before_large.active_allocs);
    CHECK(after_large.large_allocs == before_large.large_allocs);
    CHECK(after_large.total_bytes_mapped == before_large.total_bytes_mapped);

    craft_mempool_destroy(pool);
}

static void run_benchmark()
{
    printf("\n=== Benchmark: craft_mempool vs glibc malloc/free ===\n");
    printf("Batch=%zu, Warmup=%zu rounds, Measured=%zu rounds (%zu alloc+free pairs)\n",
           BENCH_BATCH, BENCH_WARMUP_ROUNDS, BENCH_ROUNDS, BENCH_BATCH * BENCH_ROUNDS);

    void* ptrs[BENCH_BATCH] = {};
    volatile uint64_t sink = 0;

    // --- Workload 1: Fixed-size 64B hot-path ---
    auto pool = craft_mempool_create(false);
    CHECK(pool != nullptr);

    const size_t rss_before = read_self_rss_kib();

    // Warm up slab pool (fault in 64 KiB slab pages before timing)
    for (size_t r = 0; r < BENCH_WARMUP_ROUNDS; r++)
    {
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            ptrs[i] = craft_mempool_alloc(pool, 64);
            ((uint8_t*)ptrs[i])[0] = (uint8_t)i;
        }
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            sink += ((const uint8_t*)ptrs[i])[0];
            craft_mempool_free(pool, ptrs[i]);
        }
    }

    const uint64_t t0 = monotonic_ns();
    for (size_t r = 0; r < BENCH_ROUNDS; r++)
    {
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            ptrs[i] = craft_mempool_alloc(pool, 64);
            ((uint8_t*)ptrs[i])[0] = (uint8_t)(i + r);
        }
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            sink += ((const uint8_t*)ptrs[i])[0];
            craft_mempool_free(pool, ptrs[i]);
        }
    }
    const uint64_t pool_fixed_ns = monotonic_ns() - t0;

    // Warm up glibc malloc
    for (size_t r = 0; r < BENCH_WARMUP_ROUNDS; r++)
    {
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            ptrs[i] = malloc(64);
            ((uint8_t*)ptrs[i])[0] = (uint8_t)i;
        }
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            sink += ((const uint8_t*)ptrs[i])[0];
            free(ptrs[i]);
        }
    }

    const uint64_t t1 = monotonic_ns();
    for (size_t r = 0; r < BENCH_ROUNDS; r++)
    {
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            ptrs[i] = malloc(64);
            ((uint8_t*)ptrs[i])[0] = (uint8_t)(i + r);
        }
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            sink += ((const uint8_t*)ptrs[i])[0];
            free(ptrs[i]);
        }
    }
    const uint64_t malloc_fixed_ns = monotonic_ns() - t1;

    // --- Workload 2: Mixed size classes (16B .. 1024B) ---
    static constexpr size_t mix_sizes[8] = {16, 24, 48, 96, 192, 384, 700, 1'024};

    for (size_t r = 0; r < BENCH_WARMUP_ROUNDS; r++)
    {
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            ptrs[i] = craft_mempool_alloc(pool, mix_sizes[i & 7U]);
            ((uint8_t*)ptrs[i])[0] = (uint8_t)i;
        }
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            sink += ((const uint8_t*)ptrs[i])[0];
            craft_mempool_free(pool, ptrs[i]);
        }
    }

    const uint64_t t2 = monotonic_ns();
    for (size_t r = 0; r < BENCH_ROUNDS; r++)
    {
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            ptrs[i] = craft_mempool_alloc(pool, mix_sizes[i & 7U]);
            ((uint8_t*)ptrs[i])[0] = (uint8_t)(i + r);
        }
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            sink += ((const uint8_t*)ptrs[i])[0];
            craft_mempool_free(pool, ptrs[i]);
        }
    }
    const uint64_t pool_mix_ns = monotonic_ns() - t2;

    for (size_t r = 0; r < BENCH_WARMUP_ROUNDS; r++)
    {
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            ptrs[i] = malloc(mix_sizes[i & 7U]);
            ((uint8_t*)ptrs[i])[0] = (uint8_t)i;
        }
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            sink += ((const uint8_t*)ptrs[i])[0];
            free(ptrs[i]);
        }
    }

    const uint64_t t3 = monotonic_ns();
    for (size_t r = 0; r < BENCH_ROUNDS; r++)
    {
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            ptrs[i] = malloc(mix_sizes[i & 7U]);
            ((uint8_t*)ptrs[i])[0] = (uint8_t)(i + r);
        }
        for (size_t i = 0; i < BENCH_BATCH; i++)
        {
            sink += ((const uint8_t*)ptrs[i])[0];
            free(ptrs[i]);
        }
    }
    const uint64_t malloc_mix_ns = monotonic_ns() - t3;

    const size_t rss_peak_bench = read_self_rss_kib();
    const size_t reclaimed = craft_mempool_shrink(pool);
    const size_t rss_after_shrink = read_self_rss_kib();

    const double total_ops = (double)(BENCH_BATCH * BENCH_ROUNDS);
    const double fixed_ratio = (pool_fixed_ns > 0)
                                   ? ((double)malloc_fixed_ns / (double)pool_fixed_ns)
                                   : 0.0;
    const double mix_ratio = (pool_mix_ns > 0)
                                 ? ((double)malloc_mix_ns / (double)pool_mix_ns)
                                 : 0.0;
    printf("Fixed 64B  | craft_mempool: %6.2f ns/op | glibc malloc: %6.2f ns/op | ratio: %.2fx\n",
           (double)pool_fixed_ns / total_ops,
           (double)malloc_fixed_ns / total_ops,
           fixed_ratio);
    printf("Mixed 16-1K| craft_mempool: %6.2f ns/op | glibc malloc: %6.2f ns/op | ratio: %.2fx\n",
           (double)pool_mix_ns / total_ops,
           (double)malloc_mix_ns / total_ops,
           mix_ratio);
    printf("RSS (/proc/self/statm): before=%zu KiB, bench=%zu KiB, after shrink(%zu KiB)=%zu KiB (sink=%" PRIu64 ")\n",
           rss_before, rss_peak_bench, reclaimed / 1'024, rss_after_shrink, (uint64_t)sink);

    craft_mempool_destroy(pool);
}

int main(int argc, char** argv)
{
    bool run_bench = false;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--bench") == 0)
        {
            run_bench = true;
        }
        else
        {
            fprintf(stderr, "usage: %s [--bench]\n",
                    (argc > 0 && argv[0] != nullptr) ? argv[0] : "test_mempool");
            return EXIT_FAILURE;
        }
    }

    if (run_bench)
    {
        run_benchmark();
        return EXIT_SUCCESS;
    }

    test_null_and_edge_cases();
    test_all_size_classes();
    test_alignment();
    test_calloc_zeroing();
    test_large_allocations();
    test_multi_slab_and_shrink();
    test_stress_shuffle();
    test_guard_double_free_and_overflow();
    printf("\nAll lab04_mempool unit tests PASSED!\n");

    return EXIT_SUCCESS;
}
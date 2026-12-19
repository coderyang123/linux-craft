#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum CraftPerfMode : uint8_t
{
    CRAFT_PERF_MODE_COMPARE = 0,
    CRAFT_PERF_MODE_NAIVE = 1,
    CRAFT_PERF_MODE_OPTIMIZED = 2,
};

enum CraftBenchKind : uint8_t
{
    CRAFT_BENCH_ALL = 0,
    CRAFT_BENCH_CACHE = 1,
    CRAFT_BENCH_FALSE_SHARING = 2,
    CRAFT_BENCH_SYSCALL = 3,
};

// Microarchitecture and benchmark constants (pure ISO C23 constexpr).
static constexpr size_t CACHE_LINE_BYTES = 64;
static constexpr double NS_PER_MS = 1'000'000.0;
static constexpr double MS_PER_SEC = 1'000.0;
static constexpr double BYTES_PER_MIB = 1'048'576.0;
static constexpr double BYTES_PER_GIB = 1'073'741'824.0;

// Benchmark 1: 2048 x 2048 uint64_t matrix = 32 MiB (exceeds typical L2/L3 caches).
static constexpr size_t MATRIX_DIM = 2'048;
static constexpr size_t MATRIX_PASSES = 4;
static constexpr size_t MATRIX_TILE = 64;
static constexpr size_t MATRIX_ELEMS = MATRIX_DIM * MATRIX_DIM;
static constexpr size_t MATRIX_BYTES = MATRIX_ELEMS * sizeof(uint64_t);

static_assert(MATRIX_BYTES % CACHE_LINE_BYTES == 0);
static_assert(MATRIX_DIM % MATRIX_TILE == 0);

// Benchmark 2: 4 threads contending on adjacent counters vs alignas(64) padded counters.
static constexpr size_t FS_THREADS = 4;
static constexpr uint64_t FS_ITERS_PER_THREAD = 80'000'000ULL;

typedef struct
{
    _Atomic uint64_t count;
} naive_counter_t;

typedef struct
{
    alignas(64) _Atomic uint64_t count;
} padded_counter_t;

static_assert(sizeof(naive_counter_t) == sizeof(uint64_t));
static_assert(sizeof(naive_counter_t) * FS_THREADS <= CACHE_LINE_BYTES);
static_assert(alignof(padded_counter_t) == CACHE_LINE_BYTES);
static_assert(sizeof(padded_counter_t) == CACHE_LINE_BYTES);

// Benchmark 3: 1-byte unbuffered write() loop vs 64 KiB buffered write() to /dev/null.
static constexpr size_t SYSCALL_BUF_SIZE = 65'536;
static constexpr size_t SYSCALL_CHUNKS = 4;
static constexpr size_t SYSCALL_TOTAL_BYTES = SYSCALL_BUF_SIZE * SYSCALL_CHUNKS;

typedef struct
{
    double elapsed_ms;
    double throughput;
    const char* unit;
    uint64_t checksum;
    uint64_t aux_count;
    bool ok;
} bench_result_t;

typedef struct
{
    pthread_mutex_t mu;
    pthread_cond_t cv;
    size_t expected;
    size_t arrived;
    bool go;
    bool abort;
} fs_start_gate_t;

typedef struct
{
    _Atomic uint64_t* counter;
    fs_start_gate_t* gate;
    uint64_t iterations;
} fs_worker_arg_t;

[[nodiscard]] static size_t detect_cache_line_bytes()
{
    auto detected = sysconf(_SC_LEVEL1_DCACHE_LINESIZE);
    if (detected > 0)
    {
        return (size_t)detected;
    }
    return CACHE_LINE_BYTES;
}

typedef uint64_t (*cache_kernel_fn_t)(const uint64_t*, size_t, size_t);
typedef bool (*syscall_kernel_fn_t)(int, size_t, uint64_t*);

[[nodiscard]] static double elapsed_ms_between(
    const struct timespec* start,
    const struct timespec* end
)
{
    auto sec_diff = (double)(end->tv_sec - start->tv_sec);
    auto nsec_diff = (double)(end->tv_nsec - start->tv_nsec);
    return (sec_diff * MS_PER_SEC) + (nsec_diff / NS_PER_MS);
}

[[nodiscard]] static double safe_speedup(double naive_ms, double opt_ms)
{
    if (opt_ms <= 0.000'001)
    {
        return naive_ms / 0.000'001;
    }
    return naive_ms / opt_ms;
}

// ============================================================================
// Benchmark 1: Cache Locality (Column-Major Thrashing vs Row-Major Blocked)
// ============================================================================

[[nodiscard]] static uint64_t bench_cache_naive(
    const uint64_t* mat,
    size_t dim,
    size_t passes
)
{
    uint64_t sum = 0;
    for (size_t p = 0; p < passes; ++p)
    {
        // Column-major traversal: jumps 16 KiB per step -> L1/L2/LLC & TLB thrashing!
        for (size_t col = 0; col < dim; ++col)
        {
            for (size_t row = 0; row < dim; ++row)
            {
                sum += mat[row * dim + col];
            }
        }
    }
    return sum;
}

[[nodiscard]] static uint64_t bench_cache_optimized(
    const uint64_t* mat,
    size_t dim,
    size_t passes
)
{
    uint64_t sum = 0;
    for (size_t p = 0; p < passes; ++p)
    {
        // Row-major tiled traversal: maximizes spatial locality and hardware prefetching.
        for (size_t row_tile = 0; row_tile < dim; row_tile += MATRIX_TILE)
        {
            for (size_t col_tile = 0; col_tile < dim; col_tile += MATRIX_TILE)
            {
                const size_t row_end = (row_tile + MATRIX_TILE < dim) ? (row_tile + MATRIX_TILE) : dim;
                const size_t col_end = (col_tile + MATRIX_TILE < dim) ? (col_tile + MATRIX_TILE) : dim;
                for (size_t row = row_tile; row < row_end; ++row)
                {
                    const uint64_t* row_ptr = mat + (row * dim);
                    for (size_t col = col_tile; col < col_end; ++col)
                    {
                        sum += row_ptr[col];
                    }
                }
            }
        }
    }
    return sum;
}

[[nodiscard]] static uint64_t* alloc_and_init_matrix()
{
    auto mat = (uint64_t*)aligned_alloc(CACHE_LINE_BYTES, MATRIX_BYTES);
    if (mat == nullptr)
    {
        return nullptr;
    }
    for (size_t row = 0; row < MATRIX_DIM; ++row)
    {
        for (size_t col = 0; col < MATRIX_DIM; ++col)
        {
            mat[row * MATRIX_DIM + col] = (uint64_t)((row * 131U + col * 17U) & 0xFFU);
        }
    }
    return mat;
}

[[nodiscard]] static bench_result_t run_cache_bench(
    const uint64_t* mat,
    bool optimized
)
{
    // Call via volatile function pointer so perf flamegraphs always preserve kernel frames.
    volatile cache_kernel_fn_t kernel = optimized ? bench_cache_optimized : bench_cache_naive;

    struct timespec t0 = {};
    struct timespec t1 = {};
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);
    auto checksum = kernel(mat, MATRIX_DIM, MATRIX_PASSES);
    (void)clock_gettime(CLOCK_MONOTONIC, &t1);

    auto ms = elapsed_ms_between(&t0, &t1);
    const double total_gib = ((double)MATRIX_BYTES * (double)MATRIX_PASSES) / BYTES_PER_GIB;
    const double throughput = (ms > 0.0) ? (total_gib / (ms / MS_PER_SEC)) : 0.0;

    return (bench_result_t){
        .elapsed_ms = ms,
        .throughput = throughput,
        .unit = "GiB/s",
        .checksum = checksum,
        .aux_count = MATRIX_ELEMS * MATRIX_PASSES,
        .ok = true,
    };
}

// ============================================================================
// Benchmark 2: Cache-Line False Sharing (Adjacent vs alignas(64) Padded)
// ============================================================================

[[nodiscard]] static bool wait_start_gate(fs_start_gate_t* gate)
{
    (void)pthread_mutex_lock(&gate->mu);
    ++gate->arrived;
    if (gate->arrived == gate->expected)
    {
        (void)pthread_cond_broadcast(&gate->cv);
    }
    while (!gate->go && !gate->abort)
    {
        (void)pthread_cond_wait(&gate->cv, &gate->mu);
    }
    bool should_run = gate->go && !gate->abort;
    (void)pthread_mutex_unlock(&gate->mu);
    return should_run;
}

static void* worker_false_sharing_naive(void* raw_arg)
{
    auto arg = (const fs_worker_arg_t*)raw_arg;
    if (!wait_start_gate(arg->gate))
    {
        return nullptr;
    }
    for (uint64_t i = 0; i < arg->iterations; ++i)
    {
        (void)atomic_fetch_add_explicit(arg->counter, 1ULL, memory_order_relaxed);
    }
    return nullptr;
}

static void* worker_false_sharing_optimized(void* raw_arg)
{
    auto arg = (const fs_worker_arg_t*)raw_arg;
    if (!wait_start_gate(arg->gate))
    {
        return nullptr;
    }
    for (uint64_t i = 0; i < arg->iterations; ++i)
    {
        (void)atomic_fetch_add_explicit(arg->counter, 1ULL, memory_order_relaxed);
    }
    return nullptr;
}

[[nodiscard]] static bench_result_t run_false_sharing_bench(bool optimized)
{
    // Align naive array to 64B so all 4 adjacent counters share ONE exact 64B cache line.
    alignas(64) naive_counter_t naive_counters[FS_THREADS] = {};
    padded_counter_t padded_counters[FS_THREADS] = {};

    for (size_t i = 0; i < FS_THREADS; ++i)
    {
        atomic_init(&naive_counters[i].count, 0ULL);
        atomic_init(&padded_counters[i].count, 0ULL);
    }

    fs_start_gate_t gate = {
        .expected = FS_THREADS,
        .arrived = 0,
        .go = false,
        .abort = false,
    };
    if (pthread_mutex_init(&gate.mu, nullptr) != 0)
    {
        (void)fprintf(stderr, "[ERROR] pthread_mutex_init failed\n");
        return (bench_result_t){};
    }
    if (pthread_cond_init(&gate.cv, nullptr) != 0)
    {
        (void)pthread_mutex_destroy(&gate.mu);
        (void)fprintf(stderr, "[ERROR] pthread_cond_init failed\n");
        return (bench_result_t){};
    }

    pthread_t threads[FS_THREADS] = {};
    fs_worker_arg_t args[FS_THREADS] = {};
    auto worker_fn = optimized ? worker_false_sharing_optimized : worker_false_sharing_naive;

    size_t spawned = 0;
    for (size_t i = 0; i < FS_THREADS; ++i)
    {
        args[i] = (fs_worker_arg_t){
            .counter = optimized ? &padded_counters[i].count : &naive_counters[i].count,
            .gate = &gate,
            .iterations = FS_ITERS_PER_THREAD,
        };
        if (pthread_create(&threads[i], nullptr, worker_fn, &args[i]) != 0)
        {
            (void)fprintf(stderr, "[ERROR] pthread_create failed at thread %zu\n", i);
            (void)pthread_mutex_lock(&gate.mu);
            gate.abort = true;
            (void)pthread_cond_broadcast(&gate.cv);
            (void)pthread_mutex_unlock(&gate.mu);
            for (size_t j = 0; j < spawned; ++j)
            {
                (void)pthread_join(threads[j], nullptr);
            }
            (void)pthread_cond_destroy(&gate.cv);
            (void)pthread_mutex_destroy(&gate.mu);
            return (bench_result_t){};
        }
        ++spawned;
    }

    struct timespec t0 = {};
    struct timespec t1 = {};
    (void)pthread_mutex_lock(&gate.mu);
    while (gate.arrived < gate.expected)
    {
        (void)pthread_cond_wait(&gate.cv, &gate.mu);
    }
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);
    gate.go = true;
    (void)pthread_cond_broadcast(&gate.cv);
    (void)pthread_mutex_unlock(&gate.mu);

    for (size_t i = 0; i < spawned; ++i)
    {
        (void)pthread_join(threads[i], nullptr);
    }
    (void)clock_gettime(CLOCK_MONOTONIC, &t1);
    (void)pthread_cond_destroy(&gate.cv);
    (void)pthread_mutex_destroy(&gate.mu);

    uint64_t total = 0;
    for (size_t i = 0; i < FS_THREADS; ++i)
    {
        total += optimized
                     ? atomic_load_explicit(&padded_counters[i].count, memory_order_relaxed)
                     : atomic_load_explicit(&naive_counters[i].count, memory_order_relaxed);
    }

    auto ms = elapsed_ms_between(&t0, &t1);
    const double total_mops = (double)total / 1'000'000.0;
    const double throughput = (ms > 0.0) ? (total_mops / (ms / MS_PER_SEC)) : 0.0;

    return (bench_result_t){
        .elapsed_ms = ms,
        .throughput = throughput,
        .unit = "M ops/s",
        .checksum = total,
        .aux_count = total,
        .ok = true,
    };
}

// ============================================================================
// Benchmark 3: Syscall Overhead (1-Byte write() vs 64 KiB Buffered write())
// ============================================================================

[[nodiscard]] static bool write_chunk_all(int fd, const uint8_t* buf, size_t len, uint64_t* calls)
{
    size_t offset = 0;
    while (offset < len)
    {
        auto n = write(fd, buf + offset, len - offset);
        ++(*calls);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            errno = EIO;
            return false;
        }
        offset += (size_t)n;
    }
    return true;
}

[[nodiscard]] static bool bench_syscall_naive(int fd, size_t total_bytes, uint64_t* out_calls)
{
    const uint8_t payload = 'A';
    uint64_t syscalls = 0;
    for (size_t i = 0; i < total_bytes; ++i)
    {
        for (;;)
        {
            auto n = write(fd, &payload, 1);
            ++syscalls;
            if (n == 1)
            {
                break;
            }
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            if (n == 0)
            {
                errno = EIO;
            }
            *out_calls = syscalls;
            return false;
        }
    }
    *out_calls = syscalls;
    return true;
}

[[nodiscard]] static bool bench_syscall_optimized(int fd, size_t total_bytes, uint64_t* out_calls)
{
    auto buf = (uint8_t*)malloc(SYSCALL_BUF_SIZE);
    if (buf == nullptr)
    {
        return false;
    }
    memset(buf, 'A', SYSCALL_BUF_SIZE);

    uint64_t syscalls = 0;
    size_t remaining = total_bytes;
    bool ok = true;
    while (remaining > 0)
    {
        const size_t chunk = remaining < SYSCALL_BUF_SIZE ? remaining : SYSCALL_BUF_SIZE;
        if (!write_chunk_all(fd, buf, chunk, &syscalls))
        {
            ok = false;
            break;
        }
        remaining -= chunk;
    }

    free(buf);
    *out_calls = syscalls;
    return ok;
}

[[nodiscard]] static bench_result_t run_syscall_bench(bool optimized)
{
    auto fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (fd < 0)
    {
        (void)fprintf(stderr, "[ERROR] Failed to open /dev/null: %s\n", strerror(errno));
        return (bench_result_t){};
    }

    volatile syscall_kernel_fn_t kernel = optimized ? bench_syscall_optimized : bench_syscall_naive;
    uint64_t syscalls = 0;

    struct timespec t0 = {};
    struct timespec t1 = {};
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);
    auto ok = kernel(fd, SYSCALL_TOTAL_BYTES, &syscalls);
    (void)clock_gettime(CLOCK_MONOTONIC, &t1);

    (void)close(fd);
    if (!ok)
    {
        (void)fprintf(stderr, "[ERROR] Syscall benchmark write failed: %s\n", strerror(errno));
        return (bench_result_t){};
    }

    auto ms = elapsed_ms_between(&t0, &t1);
    const double total_mib = (double)SYSCALL_TOTAL_BYTES / BYTES_PER_MIB;
    const double throughput = (ms > 0.0) ? (total_mib / (ms / MS_PER_SEC)) : 0.0;

    return (bench_result_t){
        .elapsed_ms = ms,
        .throughput = throughput,
        .unit = "MiB/s",
        .checksum = (uint64_t)SYSCALL_TOTAL_BYTES,
        .aux_count = syscalls,
        .ok = true,
    };
}

// ============================================================================
// Reporting & CLI Driver
// ============================================================================

static void print_single_result(
    const char* bench_name,
    const char* mode_label,
    const bench_result_t* res,
    const char* aux_label
)
{
    printf(
        "  [%-9s] %-22s : %9.2f ms | %10.2f %-7s | %s=%" PRIu64 " | checksum=%" PRIu64 "\n",
        mode_label,
        bench_name,
        res->elapsed_ms,
        res->throughput,
        res->unit,
        aux_label,
        res->aux_count,
        res->checksum
    );
}

static void print_compare_pair(
    const char* bench_name,
    const bench_result_t* naive_res,
    const bench_result_t* opt_res,
    const char* aux_label
)
{
    print_single_result(bench_name, "naive", naive_res, aux_label);
    print_single_result(bench_name, "optimized", opt_res, aux_label);

    typeof(naive_res->elapsed_ms)
    speedup = safe_speedup(naive_res->elapsed_ms, opt_res->elapsed_ms);
    printf(
        "  --> Speedup: %.2fx | Checksum match: %s\n\n",
        speedup,
        (naive_res->checksum == opt_res->checksum) ? "OK" : "MISMATCH!"
    );
}

static void print_usage(const char* prog)
{
    printf(
        "Usage: %s [OPTIONS]\n"
        "\n"
        "Linux-Craft Stage 8 Performance Tuning Arena (C23)\n"
        "\n"
        "Options:\n"
        "  --mode=MODE     naive | optimized | compare (default: compare)\n"
        "  --bench=BENCH   all | cache | false-sharing | syscall (default: all)\n"
        "  -h, --help      Show this help message\n",
        prog
    );
}

int main(int argc, char* argv[])
{
    auto mode = CRAFT_PERF_MODE_COMPARE;
    auto bench = CRAFT_BENCH_ALL;

    static const struct option LONG_OPTS[] = {
        {"mode", required_argument, nullptr, 'm'},
        {"bench", required_argument, nullptr, 'b'},
        {"help", no_argument, nullptr, 'h'},
        {},
    };

    int opt = 0;
    while ((opt = getopt_long(argc, argv, "m:b:h", LONG_OPTS, nullptr)) != -1)
    {
        switch (opt)
        {
        case 'm':
            if (strcmp(optarg, "naive") == 0)
            {
                mode = CRAFT_PERF_MODE_NAIVE;
            }
            else if (strcmp(optarg, "optimized") == 0)
            {
                mode = CRAFT_PERF_MODE_OPTIMIZED;
            }
            else if (strcmp(optarg, "compare") == 0)
            {
                mode = CRAFT_PERF_MODE_COMPARE;
            }
            else
            {
                (void)fprintf(stderr, "Unknown --mode value: '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            break;
        case 'b':
            if (strcmp(optarg, "all") == 0)
            {
                bench = CRAFT_BENCH_ALL;
            }
            else if (strcmp(optarg, "cache") == 0)
            {
                bench = CRAFT_BENCH_CACHE;
            }
            else if (strcmp(optarg, "false-sharing") == 0)
            {
                bench = CRAFT_BENCH_FALSE_SHARING;
            }
            else if (strcmp(optarg, "syscall") == 0)
            {
                bench = CRAFT_BENCH_SYSCALL;
            }
            else
            {
                (void)fprintf(stderr, "Unknown --bench value: '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            break;
        case 'h':
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    printf("==========================================================================\n");
    printf("  Linux-Craft Stage 8: Performance Tuning Arena (Pure C23)\n");
    printf("==========================================================================\n");

    // 1. Cache Locality Benchmark
    if (bench == CRAFT_BENCH_ALL || bench == CRAFT_BENCH_CACHE)
    {
        printf("\n[1/3] Cache Locality (2048x2048 uint64_t = 32 MiB x %zu passes)\n", MATRIX_PASSES);
        auto mat = alloc_and_init_matrix();
        if (mat == nullptr)
        {
            (void)fprintf(stderr, "[ERROR] Failed to allocate 32 MiB matrix\n");
            return EXIT_FAILURE;
        }

        if (mode == CRAFT_PERF_MODE_COMPARE)
        {
            auto r_naive = run_cache_bench(mat, false);
            auto r_opt = run_cache_bench(mat, true);
            print_compare_pair("Matrix Traversal", &r_naive, &r_opt, "reads");
        }
        else
        {
            auto r = run_cache_bench(mat, mode == CRAFT_PERF_MODE_OPTIMIZED);
            print_single_result(
                "Matrix Traversal",
                mode == CRAFT_PERF_MODE_OPTIMIZED ? "optimized" : "naive",
                &r,
                "reads"
            );
        }
        free(mat);
    }

    // 2. False Sharing Benchmark
    if (bench == CRAFT_BENCH_ALL || bench == CRAFT_BENCH_FALSE_SHARING)
    {
        printf(
            "\n[2/3] Cache-Line False Sharing (%zu threads x %" PRIu64 " atomic increments)\n",
            FS_THREADS,
            FS_ITERS_PER_THREAD
        );
        const size_t detected_line = detect_cache_line_bytes();
        printf(
            "      Layout: naive sizeof=%zuB (same %zuB line) vs padded alignas(%zu) sizeof=%zuB"
            " (detected L1D line=%zuB)\n",
            sizeof(naive_counter_t),
            CACHE_LINE_BYTES,
            CACHE_LINE_BYTES,
            sizeof(padded_counter_t),
            detected_line
        );

        if (mode == CRAFT_PERF_MODE_COMPARE)
        {
            auto r_naive = run_false_sharing_bench(false);
            auto r_opt = run_false_sharing_bench(true);
            if (!r_naive.ok || !r_opt.ok)
            {
                return EXIT_FAILURE;
            }
            print_compare_pair("Atomic Counters", &r_naive, &r_opt, "ops");
        }
        else
        {
            auto r = run_false_sharing_bench(mode == CRAFT_PERF_MODE_OPTIMIZED);
            if (!r.ok)
            {
                return EXIT_FAILURE;
            }
            print_single_result(
                "Atomic Counters",
                mode == CRAFT_PERF_MODE_OPTIMIZED ? "optimized" : "naive",
                &r,
                "ops"
            );
        }
    }

    // 3. Syscall Overhead Benchmark
    if (bench == CRAFT_BENCH_ALL || bench == CRAFT_BENCH_SYSCALL)
    {
        printf(
            "\n[3/3] Syscall Overhead (%zu bytes to /dev/null: 1B write vs %zuB buffered)\n",
            SYSCALL_TOTAL_BYTES,
            SYSCALL_BUF_SIZE
        );

        if (mode == CRAFT_PERF_MODE_COMPARE)
        {
            auto r_naive = run_syscall_bench(false);
            auto r_opt = run_syscall_bench(true);
            if (!r_naive.ok || !r_opt.ok)
            {
                return EXIT_FAILURE;
            }
            print_compare_pair("Buffered I/O", &r_naive, &r_opt, "syscalls");
        }
        else
        {
            auto r = run_syscall_bench(mode == CRAFT_PERF_MODE_OPTIMIZED);
            if (!r.ok)
            {
                return EXIT_FAILURE;
            }
            print_single_result(
                "Buffered I/O",
                mode == CRAFT_PERF_MODE_OPTIMIZED ? "optimized" : "naive",
                &r,
                "syscalls"
            );
        }
    }

    return EXIT_SUCCESS;
}
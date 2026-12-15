#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "deque.h"
#include "threadpool.h"

#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void check_cond(bool cond, const char* expr, int line)
{
    if (!cond)
    {
        fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, line, expr);
        abort();
    }
}

#define CHECK(expr) check_cond((expr), #expr, __LINE__)

/* ============================================================================
 * Test 1: Chase-Lev Deque Single-Thread LIFO / FIFO / Capacity Verification
 * ============================================================================ */
static void test_deque_single_thread()
{
    printf("[TEST] Chase-Lev deque single-thread semantics...\n");

    ws_deque_t* d = aligned_alloc(alignof(ws_deque_t), sizeof(ws_deque_t));
    CHECK(d != nullptr);
    ws_deque_init(d);

    ws_item_t out = nullptr;
    CHECK(!ws_deque_pop_bottom(d, &out));
    CHECK(ws_deque_steal_top(d, &out) == WS_STEAL_EMPTY);

    /* Fill up to full capacity and verify bounded rejection on overflow. */
    for (size_t i = 0; i < WS_DEQUE_CAPACITY; ++i)
    {
        CHECK(ws_deque_push_bottom(d, (ws_item_t)(uintptr_t)(i + 1)));
    }
    CHECK(ws_deque_approx_size(d) == WS_DEQUE_CAPACITY);
    CHECK(!ws_deque_push_bottom(d, (ws_item_t)(uintptr_t)9'999));

    /* Steal 100 items from top: strictly FIFO (1..100). */
    for (size_t i = 0; i < 100; ++i)
    {
        auto st = ws_deque_steal_top(d, &out);
        CHECK(st == WS_STEAL_SUCCESS);
        CHECK((uintptr_t)out == i + 1);
    }

    /* Pop remaining items from bottom: strictly LIFO (WS_DEQUE_CAPACITY..101). */
    for (size_t i = WS_DEQUE_CAPACITY; i > 100; --i)
    {
        CHECK(ws_deque_pop_bottom(d, &out));
        CHECK((uintptr_t)out == i);
    }

    CHECK(ws_deque_approx_size(d) == 0);
    CHECK(!ws_deque_pop_bottom(d, &out));
    CHECK(ws_deque_steal_top(d, &out) == WS_STEAL_EMPTY);

    free(d);
    printf("[PASS] Chase-Lev deque single-thread semantics\n");
}

/* ============================================================================
 * Test 2: Chase-Lev Deque Multi-Thief Stress Test (Exact Once Verification)
 * ============================================================================ */
typedef struct deque_stress_ctx
{
    ws_deque_t* deque;
    _Atomic uint8_t* seen;
    _Atomic size_t stolen_count;
    _Atomic bool owner_done;
} deque_stress_ctx_t;

static void* thief_thread_main(void* arg)
{
    auto ctx = (deque_stress_ctx_t*)arg;

    for (;;)
    {
        ws_item_t raw = nullptr;
        auto st = ws_deque_steal_top(ctx->deque, &raw);
        if (st == WS_STEAL_SUCCESS)
        {
            auto idx = (size_t)((uintptr_t)raw - 1);
            uint8_t prev = atomic_fetch_add_explicit(&ctx->seen[idx], 1, memory_order_relaxed);
            CHECK(prev == 0);
            atomic_fetch_add_explicit(&ctx->stolen_count, 1, memory_order_relaxed);
        }
        else if (st == WS_STEAL_EMPTY)
        {
            if (atomic_load_explicit(&ctx->owner_done, memory_order_acquire) &&
                ws_deque_approx_size(ctx->deque) == 0)
            {
                /* Final verification steal after observing owner_done. */
                if (ws_deque_steal_top(ctx->deque, &raw) == WS_STEAL_SUCCESS)
                {
                    auto idx = (size_t)((uintptr_t)raw - 1);
                    uint8_t prev = atomic_fetch_add_explicit(
                        &ctx->seen[idx], 1, memory_order_relaxed);
                    CHECK(prev == 0);
                    atomic_fetch_add_explicit(&ctx->stolen_count, 1, memory_order_relaxed);
                    continue;
                }
                break;
            }
        }
    }

    return nullptr;
}

static void test_deque_multi_thief_stress()
{
    printf("[TEST] Chase-Lev deque multi-thief stress test...\n");

    constexpr size_t TOTAL_ITEMS = 50'000;
    constexpr size_t NUM_THIEVES = 4;

    ws_deque_t* d = aligned_alloc(alignof(ws_deque_t), sizeof(ws_deque_t));
    CHECK(d != nullptr);
    ws_deque_init(d);

    _Atomic uint8_t * seen = malloc(TOTAL_ITEMS * sizeof(*seen));
    CHECK(seen != nullptr);
    for (size_t i = 0; i < TOTAL_ITEMS; ++i)
    {
        atomic_init(&seen[i], (uint8_t)0);
    }

    deque_stress_ctx_t ctx = {};
    ctx.deque = d;
    ctx.seen = seen;
    atomic_init(&ctx.stolen_count, (size_t)0);
    atomic_init(&ctx.owner_done, false);

    pthread_t thieves[NUM_THIEVES] = {};
    for (size_t i = 0; i < NUM_THIEVES; ++i)
    {
        CHECK(pthread_create(&thieves[i], nullptr, thief_thread_main, &ctx) == 0);
    }

    size_t popped_count = 0;
    size_t pushed = 0;
    while (pushed < TOTAL_ITEMS)
    {
        /* Push a burst so thieves have items to steal, then pop half locally. */
        size_t burst = 0;
        while (pushed < TOTAL_ITEMS && burst < 128)
        {
            if (ws_deque_push_bottom(d, (ws_item_t)(uintptr_t)(pushed + 1)))
            {
                pushed += 1;
                burst += 1;
            }
            else
            {
                break;
            }
        }

        for (size_t k = 0; k < 64; ++k)
        {
            ws_item_t raw = nullptr;
            if (!ws_deque_pop_bottom(d, &raw))
            {
                break;
            }
            auto idx = (size_t)((uintptr_t)raw - 1);
            uint8_t prev = atomic_fetch_add_explicit(&seen[idx], 1, memory_order_relaxed);
            CHECK(prev == 0);
            popped_count += 1;
        }
    }

    /* Owner drains any remaining items concurrently with thieves. */
    ws_item_t rem = nullptr;
    while (ws_deque_pop_bottom(d, &rem))
    {
        auto idx = (size_t)((uintptr_t)rem - 1);
        uint8_t prev = atomic_fetch_add_explicit(&seen[idx], 1, memory_order_relaxed);
        CHECK(prev == 0);
        popped_count += 1;
    }

    atomic_store_explicit(&ctx.owner_done, true, memory_order_release);

    for (size_t i = 0; i < NUM_THIEVES; ++i)
    {
        CHECK(pthread_join(thieves[i], nullptr) == 0);
    }

    size_t stolen = atomic_load_explicit(&ctx.stolen_count, memory_order_relaxed);
    CHECK(popped_count + stolen == TOTAL_ITEMS);

    for (size_t i = 0; i < TOTAL_ITEMS; ++i)
    {
        CHECK(atomic_load_explicit(&seen[i], memory_order_relaxed) == 1);
    }

    printf("       (owner popped=%zu, thieves stole=%zu, total=%zu)\n",
           popped_count, stolen, TOTAL_ITEMS);

    free(seen);
    free(d);
    printf("[PASS] Chase-Lev deque multi-thief stress test\n");
}

/* ============================================================================
 * Test 3: Parallel Sum of 10'000 Tasks
 * ============================================================================ */
typedef struct sum_task_arg
{
    _Atomic int64_t* accumulator;
    int64_t value;
} sum_task_arg_t;

static void* sum_task_fn(void* arg)
{
    auto s = (sum_task_arg_t*)arg;
    atomic_fetch_add_explicit(s->accumulator, s->value, memory_order_relaxed);
    return nullptr;
}

static void test_threadpool_parallel_sum()
{
    printf("[TEST] Thread pool parallel sum of 10'000 tasks...\n");

    constexpr size_t NUM_TASKS = 10'000;
    constexpr size_t NUM_WORKERS = 4;

    auto tp = craft_tp_create(NUM_WORKERS);
    CHECK(tp != nullptr);

    _Atomic int64_t total = 0;
    sum_task_arg_t* args = malloc(NUM_TASKS * sizeof(*args));
    CHECK(args != nullptr);

    for (size_t i = 0; i < NUM_TASKS; ++i)
    {
        args[i] = (sum_task_arg_t){
            .accumulator = &total,
            .value = (int64_t)(i + 1),
        };
        CHECK(craft_tp_submit(tp, sum_task_fn, &args[i]));
    }

    craft_tp_wait_idle(tp);

    int64_t expected = ((int64_t)NUM_TASKS * ((int64_t)NUM_TASKS + 1)) / 2;
    int64_t observed = atomic_load_explicit(&total, memory_order_acquire);
    CHECK(observed == expected);

    craft_tp_destroy(tp);
    free(args);

    printf("       (sum=%" PRId64 ", expected=%" PRId64 ")\n", observed, expected);
    printf("[PASS] Thread pool parallel sum of 10'000 tasks\n");
}

/* ============================================================================
 * Test 4: craft_future_t Async Result Verification & Early Destroy Safety
 * ============================================================================ */
static void* square_task_fn(void* arg)
{
    auto val = (int64_t)(uintptr_t)arg;
    auto boxed = (int64_t*)malloc(sizeof(int64_t));
    CHECK(boxed != nullptr);
    *boxed = val * val;
    return boxed;
}

static void* discardable_task_fn(void* arg)
{
    auto counter = (_Atomic
    size_t *)arg;
    atomic_fetch_add_explicit(counter, 1, memory_order_release);
    return nullptr;
}

static void test_threadpool_futures()
{
    printf("[TEST] craft_future_t async return values & refcount lifecycle...\n");

    constexpr size_t NUM_FUTURES = 256;
    auto tp = craft_tp_create(4);
    CHECK(tp != nullptr);

    craft_future_t* futures[NUM_FUTURES] = {};
    for (size_t i = 0; i < NUM_FUTURES; ++i)
    {
        futures[i] = craft_tp_submit_future(tp, square_task_fn, (void*)(uintptr_t)(i + 1));
        CHECK(futures[i] != nullptr);
    }

    for (size_t i = 0; i < NUM_FUTURES; ++i)
    {
        auto boxed = (int64_t*)craft_future_get(futures[i]);
        CHECK(boxed != nullptr);
        CHECK(craft_future_get_state(futures[i]) == CRAFT_FUTURE_READY);
        int64_t expected = (int64_t)(i + 1) * (int64_t)(i + 1);
        CHECK(*boxed == expected);
        free(boxed);
        craft_future_destroy(futures[i]);
    }

    /* Verify releasing a future BEFORE the task completes never causes UAF/leak. */
    _Atomic size_t done_counter = 0;
    constexpr size_t EARLY_RELEASE_COUNT = 64;
    for (size_t i = 0; i < EARLY_RELEASE_COUNT; ++i)
    {
        auto fut = craft_tp_submit_future(tp, discardable_task_fn, &done_counter);
        CHECK(fut != nullptr);
        craft_future_destroy(fut);
    }

    craft_tp_wait_idle(tp);
    CHECK(atomic_load_explicit(&done_counter, memory_order_acquire) == EARLY_RELEASE_COUNT);

    craft_tp_destroy(tp);
    printf("[PASS] craft_future_t async return values & refcount lifecycle\n");
}

/* ============================================================================
 * Test 5: Nested Task Submission & Worker-to-Worker Work Stealing
 * ============================================================================ */
typedef struct nested_ctx
{
    craft_threadpool_t* tp;
    _Atomic int64_t child_sum;
    _Atomic size_t children_done;
    _Atomic size_t stolen_by_other_thread;
    pthread_t parent_tid;
    size_t num_children;
} nested_ctx_t;

typedef struct child_arg
{
    nested_ctx_t* ctx;
    int64_t value;
} child_arg_t;

static void* nested_child_fn(void* arg)
{
    auto c = (child_arg_t*)arg;
    auto ctx = c->ctx;

    /* Small CPU work so child tasks overlap across sibling workers. */
    volatile uint64_t spin = 0;
    for (uint64_t i = 0; i < 20'000; ++i)
    {
        spin += i;
    }
    (void)spin;

    if (!pthread_equal(pthread_self(), ctx->parent_tid))
    {
        atomic_fetch_add_explicit(&ctx->stolen_by_other_thread, 1, memory_order_relaxed);
    }

    atomic_fetch_add_explicit(&ctx->child_sum, c->value, memory_order_relaxed);
    atomic_fetch_add_explicit(&ctx->children_done, 1, memory_order_release);
    free(c);
    return nullptr;
}

static void* nested_parent_fn(void* arg)
{
    auto ctx = (nested_ctx_t*)arg;
    ctx->parent_tid = pthread_self();

    /*
     * Submitting from inside a worker pushes directly onto this worker's own
     * Chase-Lev deque via tls_worker_id.
     */
    for (size_t i = 0; i < ctx->num_children; ++i)
    {
        auto c = (child_arg_t*)malloc(sizeof(child_arg_t));
        CHECK(c != nullptr);
        *c = (child_arg_t){
            .ctx = ctx,
            .value = (int64_t)(i + 1),
        };
        CHECK(craft_tp_submit(ctx->tp, nested_child_fn, c));
    }

    /* Keep parent busy briefly so idle sibling workers actively steal from its deque. */
    for (size_t spin = 0; spin < 200'000; ++spin)
    {
        if (atomic_load_explicit(&ctx->stolen_by_other_thread, memory_order_relaxed) > 0)
        {
            break;
        }
        if ((spin % 1'000) == 0)
        {
            sched_yield();
        }
    }

    return nullptr;
}

static void test_threadpool_nested_stealing()
{
    printf("[TEST] Nested task submission & worker-to-worker stealing...\n");

    constexpr size_t NUM_CHILDREN = 256;
    auto tp = craft_tp_create(4);
    CHECK(tp != nullptr);

    nested_ctx_t ctx = {};
    ctx.tp = tp;
    ctx.num_children = NUM_CHILDREN;
    atomic_init(&ctx.child_sum, (int64_t)0);
    atomic_init(&ctx.children_done, (size_t)0);
    atomic_init(&ctx.stolen_by_other_thread, (size_t)0);

    CHECK(craft_tp_submit(tp, nested_parent_fn, &ctx));
    craft_tp_wait_idle(tp);

    size_t done = atomic_load_explicit(&ctx.children_done, memory_order_acquire);
    int64_t sum = atomic_load_explicit(&ctx.child_sum, memory_order_acquire);
    size_t stolen = atomic_load_explicit(&ctx.stolen_by_other_thread, memory_order_relaxed);
    int64_t expected_sum = ((int64_t)NUM_CHILDREN * ((int64_t)NUM_CHILDREN + 1)) / 2;

    CHECK(done == NUM_CHILDREN);
    CHECK(sum == expected_sum);
    CHECK(stolen > 0);

    printf("       (children=%zu, stolen_by_siblings=%zu, sum=%" PRId64 ")\n",
           done, stolen, sum);

    craft_tp_destroy(tp);
    printf("[PASS] Nested task submission & worker-to-worker stealing\n");
}

/* ============================================================================
 * Test 6: Graceful Shutdown Drains Pending Tasks Cleanly
 * ============================================================================ */
static void* drain_task_fn(void* arg)
{
    auto counter = (_Atomic
    size_t *)arg;
    atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
    return nullptr;
}

static void test_threadpool_graceful_shutdown()
{
    printf("[TEST] Graceful shutdown drains all submitted tasks...\n");

    constexpr size_t NUM_TASKS = 2'000;
    auto tp = craft_tp_create(4);
    CHECK(tp != nullptr);

    _Atomic size_t executed = 0;
    for (size_t i = 0; i < NUM_TASKS; ++i)
    {
        CHECK(craft_tp_submit(tp, drain_task_fn, &executed));
    }

    /* Call destroy immediately without wait_idle; destroy must drain all tasks. */
    craft_tp_destroy(tp);

    CHECK(atomic_load_explicit(&executed, memory_order_acquire) == NUM_TASKS);
    printf("[PASS] Graceful shutdown drains all submitted tasks\n");
}

int main()
{
    printf("=== lab05_threadpool Test Suite (Modern C23) ===\n");

    test_deque_single_thread();
    test_deque_multi_thief_stress();
    test_threadpool_parallel_sum();
    test_threadpool_futures();
    test_threadpool_nested_stealing();
    test_threadpool_graceful_shutdown();

    printf("=== ALL TESTS PASSED ===\n");
    return 0;
}

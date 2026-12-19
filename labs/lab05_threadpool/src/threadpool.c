#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "threadpool.h"
#include "deque.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdckdint.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

static constexpr size_t DEFAULT_FALLBACK_WORKERS = 4;
static constexpr uint64_t GLOBAL_POLL_INTERVAL = 61;
static constexpr size_t MAX_STEAL_ROUNDS = 2;

typedef struct craft_task
{
    craft_task_fn fn;
    void* arg;
    craft_future_t* future;
    struct craft_task* next;
} craft_task_t;

struct craft_future
{
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    void* result;
    craft_future_state_t state;
    _Atomic uint32_t ref_count;
};

typedef struct craft_worker
{
    ws_deque_t deque;
    alignas(WS_CACHE_LINE_SIZE) craft_threadpool_t* pool;
    pthread_t thread;
    size_t id;
    uint64_t rng_state;
} craft_worker_t;

static_assert(alignof(craft_worker_t) == WS_CACHE_LINE_SIZE);
static_assert(sizeof(craft_worker_t) % WS_CACHE_LINE_SIZE == 0);

struct craft_threadpool
{
    craft_worker_t* workers;
    size_t num_workers;

    pthread_mutex_t global_mutex;
    craft_task_t* global_head;
    craft_task_t* global_tail;

    pthread_mutex_t park_mutex;
    pthread_cond_t work_cond;
    pthread_cond_t idle_cond;
    bool shutdown;

    alignas(WS_CACHE_LINE_SIZE) _Atomic size_t inflight_tasks;
    alignas(WS_CACHE_LINE_SIZE) _Atomic int64_t queued_tasks;
    alignas(WS_CACHE_LINE_SIZE) _Atomic size_t sleeping_workers;
    alignas(WS_CACHE_LINE_SIZE) _Atomic bool accepting;
    alignas(WS_CACHE_LINE_SIZE) _Atomic size_t active_submitters;
};

static_assert(alignof(craft_threadpool_t) == WS_CACHE_LINE_SIZE);
static_assert(sizeof(craft_threadpool_t) % WS_CACHE_LINE_SIZE == 0);

/*
 * Thread-local identity of the current worker.
 * Tracking both pool pointer and worker index guarantees single-producer
 * Chase-Lev safety even when multiple thread pools coexist in one process.
 */
static thread_local craft_threadpool_t* tls_worker_pool = nullptr;
static thread_local int64_t tls_worker_id = -1;

static uint64_t xorshift64(uint64_t* state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static size_t detect_online_cpus()
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n <= 0)
    {
        return DEFAULT_FALLBACK_WORKERS;
    }
    return (size_t)n;
}

static void craft_future_release(craft_future_t* fut)
{
    if (atomic_fetch_sub_explicit(&fut->ref_count, 1, memory_order_acq_rel) == 1)
    {
        pthread_cond_destroy(&fut->cond);
        pthread_mutex_destroy(&fut->mutex);
        free(fut);
    }
}

static craft_future_t* craft_future_create()
{
    craft_future_t* fut = malloc(sizeof(*fut));
    if (fut == nullptr)
    {
        return nullptr;
    }

    if (pthread_mutex_init(&fut->mutex, nullptr) != 0)
    {
        free(fut);
        return nullptr;
    }

    if (pthread_cond_init(&fut->cond, nullptr) != 0)
    {
        pthread_mutex_destroy(&fut->mutex);
        free(fut);
        return nullptr;
    }

    fut->result = nullptr;
    fut->state = CRAFT_FUTURE_PENDING;
    atomic_init(&fut->ref_count, (uint32_t)2);
    return fut;
}

static void craft_future_complete(
    craft_future_t* fut, void* result, craft_future_state_t final_state)
{
    pthread_mutex_lock(&fut->mutex);
    fut->result = result;
    fut->state = final_state;
    pthread_cond_broadcast(&fut->cond);
    pthread_mutex_unlock(&fut->mutex);
    craft_future_release(fut);
}

static void global_queue_push(craft_threadpool_t* tp, craft_task_t* task)
{
    task->next = nullptr;
    pthread_mutex_lock(&tp->global_mutex);
    if (tp->global_tail != nullptr)
    {
        tp->global_tail->next = task;
        tp->global_tail = task;
    }
    else
    {
        tp->global_head = task;
        tp->global_tail = task;
    }
    pthread_mutex_unlock(&tp->global_mutex);
}

static craft_task_t* global_queue_pop(craft_threadpool_t* tp)
{
    pthread_mutex_lock(&tp->global_mutex);
    auto task = tp->global_head;
    if (task != nullptr)
    {
        tp->global_head = task->next;
        if (tp->global_head == nullptr)
        {
            tp->global_tail = nullptr;
        }
        task->next = nullptr;
    }
    pthread_mutex_unlock(&tp->global_mutex);
    return task;
}

static craft_task_t* try_steal_from_peers(craft_threadpool_t* tp, craft_worker_t* self)
{
    if (tp->num_workers <= 1)
    {
        return nullptr;
    }

    for (size_t round = 0; round < MAX_STEAL_ROUNDS; ++round)
    {
        bool saw_contention = false;
        size_t start = (size_t)(xorshift64(&self->rng_state) % tp->num_workers);

        for (size_t offset = 0; offset < tp->num_workers; ++offset)
        {
            size_t victim = (start + offset) % tp->num_workers;
            if (victim == self->id)
            {
                continue;
            }

            ws_item_t raw = nullptr;
            auto status = ws_deque_steal_top(&tp->workers[victim].deque, &raw);
            if (status == WS_STEAL_SUCCESS)
            {
                return (craft_task_t*)raw;
            }
            if (status == WS_STEAL_ABORT)
            {
                saw_contention = true;
            }
        }

        if (!saw_contention)
        {
            break;
        }
    }

    return nullptr;
}

static craft_task_t* acquire_next_task(
    craft_threadpool_t* tp, craft_worker_t* self, uint64_t local_tick)
{
    /* Periodically poll the global injector queue to prevent starvation. */
    if (local_tick > 0 && (local_tick % GLOBAL_POLL_INTERVAL) == 0)
    {
        auto global_task = global_queue_pop(tp);
        if (global_task != nullptr)
        {
            return global_task;
        }
    }

    /* Fast path: LIFO pop from this worker's own lock-free Chase-Lev deque. */
    ws_item_t raw = nullptr;
    if (ws_deque_pop_bottom(&self->deque, &raw))
    {
        return (craft_task_t*)raw;
    }

    /* Fallback 1: FIFO pop from the shared global MPMC injector queue. */
    auto global_task = global_queue_pop(tp);
    if (global_task != nullptr)
    {
        return global_task;
    }

    /* Fallback 2: FIFO work-stealing from randomized sibling workers. */
    return try_steal_from_peers(tp, self);
}

static void execute_task(craft_threadpool_t* tp, craft_task_t* task)
{
    atomic_fetch_sub_explicit(&tp->queued_tasks, 1, memory_order_seq_cst);

    void* res = task->fn(task->arg);
    if (task->future != nullptr)
    {
        craft_future_complete(task->future, res, CRAFT_FUTURE_READY);
    }

    free(task);

    if (atomic_fetch_sub_explicit(&tp->inflight_tasks, 1, memory_order_acq_rel) == 1)
    {
        pthread_mutex_lock(&tp->park_mutex);
        pthread_cond_broadcast(&tp->idle_cond);
        pthread_mutex_unlock(&tp->park_mutex);
    }
}

static void* worker_main(void* arg)
{
    auto self = (craft_worker_t*)arg;
    auto tp = self->pool;

    tls_worker_pool = tp;
    tls_worker_id = (int64_t)self->id;

    uint64_t local_tick = 0;

    for (;;)
    {
        auto task = acquire_next_task(tp, self, local_tick);
        if (task != nullptr)
        {
            local_tick += 1;
            execute_task(tp, task);
            continue;
        }

        /*
         * Dekker seq_cst park/unpark protocol:
         * Publish sleeping_workers += 1 BEFORE checking queued_tasks <= 0.
         * Submitters publish queued_tasks += 1 BEFORE checking sleeping_workers > 0.
         * This guarantees zero lost wakeups while allowing idle workers to sleep
         * at ~0% CPU usage.
         */
        pthread_mutex_lock(&tp->park_mutex);
        atomic_fetch_add_explicit(&tp->sleeping_workers, 1, memory_order_seq_cst);

        while (!tp->shutdown &&
            atomic_load_explicit(&tp->queued_tasks, memory_order_seq_cst) <= 0)
        {
            pthread_cond_wait(&tp->work_cond, &tp->park_mutex);
        }

        bool should_exit = tp->shutdown &&
            atomic_load_explicit(&tp->queued_tasks, memory_order_seq_cst) <= 0;

        atomic_fetch_sub_explicit(&tp->sleeping_workers, 1, memory_order_seq_cst);
        pthread_mutex_unlock(&tp->park_mutex);

        if (should_exit)
        {
            break;
        }

        /* Yield briefly if queued_tasks > 0 due to a concurrent push/steal race. */
        if (atomic_load_explicit(&tp->queued_tasks, memory_order_relaxed) > 0)
        {
            sched_yield();
        }
    }

    tls_worker_pool = nullptr;
    tls_worker_id = -1;
    return nullptr;
}

static bool craft_tp_submit_internal(
    craft_threadpool_t* tp, craft_task_fn fn, void* arg, craft_future_t* future)
{
    if (tp == nullptr || fn == nullptr)
    {
        return false;
    }

    bool is_internal_worker = (tls_worker_pool == tp && tls_worker_id >= 0);
    if (!is_internal_worker)
    {
        /*
         * Dekker seq_cst gate against craft_tp_shutdown()/craft_tp_destroy():
         * publish active_submitters += 1 BEFORE reading accepting. Shutdown
         * publishes accepting = false BEFORE reading active_submitters == 0.
         */
        atomic_fetch_add_explicit(&tp->active_submitters, 1, memory_order_seq_cst);
        if (!atomic_load_explicit(&tp->accepting, memory_order_seq_cst))
        {
            atomic_fetch_sub_explicit(&tp->active_submitters, 1, memory_order_release);
            return false;
        }
    }

    craft_task_t* task = malloc(sizeof(*task));
    if (task == nullptr)
    {
        if (!is_internal_worker)
        {
            atomic_fetch_sub_explicit(&tp->active_submitters, 1, memory_order_release);
        }
        return false;
    }

    *task = (craft_task_t){
        .fn = fn,
        .arg = arg,
        .future = future,
        .next = nullptr,
    };

    atomic_fetch_add_explicit(&tp->inflight_tasks, 1, memory_order_acq_rel);

    /*
     * Publish queued_tasks += 1 BEFORE pushing so a thief/worker that pops the
     * task immediately can never decrement queued_tasks below zero. The seq_cst
     * read of sleeping_workers AFTER push still pairs with the worker's seq_cst
     * sleeping_workers += 1 -> queued_tasks <= 0 check, preventing lost wakeups.
     */
    atomic_fetch_add_explicit(&tp->queued_tasks, 1, memory_order_seq_cst);

    bool pushed_local = false;
    if (is_internal_worker)
    {
        auto worker_idx = (size_t)tls_worker_id;
        pushed_local = ws_deque_push_bottom(&tp->workers[worker_idx].deque, task);
    }

    if (!pushed_local)
    {
        global_queue_push(tp, task);
    }

    if (atomic_load_explicit(&tp->sleeping_workers, memory_order_seq_cst) > 0)
    {
        pthread_mutex_lock(&tp->park_mutex);
        pthread_cond_signal(&tp->work_cond);
        pthread_mutex_unlock(&tp->park_mutex);
    }

    if (!is_internal_worker)
    {
        atomic_fetch_sub_explicit(&tp->active_submitters, 1, memory_order_release);
    }

    return true;
}

craft_threadpool_t* craft_tp_create(size_t num_workers)
{
    if (num_workers == 0)
    {
        num_workers = detect_online_cpus();
    }

    size_t workers_bytes = 0;
    if (ckd_mul(&workers_bytes, num_workers, sizeof(craft_worker_t)))
    {
        return nullptr;
    }

    craft_threadpool_t* tp = aligned_alloc(
        alignof(craft_threadpool_t), sizeof(craft_threadpool_t));
    if (tp == nullptr)
    {
        return nullptr;
    }

    tp->workers = nullptr;
    tp->num_workers = num_workers;
    tp->global_head = nullptr;
    tp->global_tail = nullptr;
    tp->shutdown = false;

    atomic_init(&tp->inflight_tasks, (size_t)0);
    atomic_init(&tp->queued_tasks, (int64_t)0);
    atomic_init(&tp->sleeping_workers, (size_t)0);
    atomic_init(&tp->accepting, true);
    atomic_init(&tp->active_submitters, (size_t)0);

    if (pthread_mutex_init(&tp->global_mutex, nullptr) != 0)
    {
        free(tp);
        return nullptr;
    }

    if (pthread_mutex_init(&tp->park_mutex, nullptr) != 0)
    {
        pthread_mutex_destroy(&tp->global_mutex);
        free(tp);
        return nullptr;
    }

    if (pthread_cond_init(&tp->work_cond, nullptr) != 0)
    {
        pthread_mutex_destroy(&tp->park_mutex);
        pthread_mutex_destroy(&tp->global_mutex);
        free(tp);
        return nullptr;
    }

    if (pthread_cond_init(&tp->idle_cond, nullptr) != 0)
    {
        pthread_cond_destroy(&tp->work_cond);
        pthread_mutex_destroy(&tp->park_mutex);
        pthread_mutex_destroy(&tp->global_mutex);
        free(tp);
        return nullptr;
    }

    tp->workers = aligned_alloc(alignof(craft_worker_t), workers_bytes);
    if (tp->workers == nullptr)
    {
        pthread_cond_destroy(&tp->idle_cond);
        pthread_cond_destroy(&tp->work_cond);
        pthread_mutex_destroy(&tp->park_mutex);
        pthread_mutex_destroy(&tp->global_mutex);
        free(tp);
        return nullptr;
    }

    for (size_t i = 0; i < num_workers; ++i)
    {
        ws_deque_init(&tp->workers[i].deque);
        tp->workers[i].pool = tp;
        tp->workers[i].id = i;
        tp->workers[i].rng_state =
            0x9E37'79B9'7F4A'7C15ULL ^ ((uint64_t)(i + 1) * 0xBF58'476D'1CE4'E5B9ULL);
        if (tp->workers[i].rng_state == 0)
        {
            tp->workers[i].rng_state = 1;
        }
    }

    size_t created = 0;
    for (size_t i = 0; i < num_workers; ++i)
    {
        if (pthread_create(&tp->workers[i].thread, nullptr, worker_main, &tp->workers[i]) != 0)
        {
            atomic_store_explicit(&tp->accepting, false, memory_order_release);
            pthread_mutex_lock(&tp->park_mutex);
            tp->shutdown = true;
            pthread_cond_broadcast(&tp->work_cond);
            pthread_mutex_unlock(&tp->park_mutex);

            for (size_t j = 0; j < created; ++j)
            {
                pthread_join(tp->workers[j].thread, nullptr);
            }

            free(tp->workers);
            pthread_cond_destroy(&tp->idle_cond);
            pthread_cond_destroy(&tp->work_cond);
            pthread_mutex_destroy(&tp->park_mutex);
            pthread_mutex_destroy(&tp->global_mutex);
            free(tp);
            return nullptr;
        }
        created += 1;
    }

    return tp;
}

bool craft_tp_submit(craft_threadpool_t* tp, craft_task_fn fn, void* arg)
{
    return craft_tp_submit_internal(tp, fn, arg, nullptr);
}

craft_future_t* craft_tp_submit_future(
    craft_threadpool_t* tp, craft_task_fn fn, void* arg)
{
    if (tp == nullptr || fn == nullptr)
    {
        return nullptr;
    }

    auto fut = craft_future_create();
    if (fut == nullptr)
    {
        return nullptr;
    }

    if (!craft_tp_submit_internal(tp, fn, arg, fut))
    {
        pthread_cond_destroy(&fut->cond);
        pthread_mutex_destroy(&fut->mutex);
        free(fut);
        return nullptr;
    }

    return fut;
}

void craft_tp_wait_idle(craft_threadpool_t* tp)
{
    if (tp == nullptr)
    {
        return;
    }

    pthread_mutex_lock(&tp->park_mutex);
    while (atomic_load_explicit(&tp->inflight_tasks, memory_order_acquire) > 0)
    {
        pthread_cond_wait(&tp->idle_cond, &tp->park_mutex);
    }
    pthread_mutex_unlock(&tp->park_mutex);
}

void craft_tp_shutdown(craft_threadpool_t* tp)
{
    if (tp == nullptr)
    {
        return;
    }

    /*
     * Reject new external submissions before waiting for any in-flight external
     * submitter to finish publishing its task and releasing active_submitters.
     */
    atomic_store_explicit(&tp->accepting, false, memory_order_seq_cst);
    while (atomic_load_explicit(&tp->active_submitters, memory_order_seq_cst) != 0)
    {
        sched_yield();
    }

    craft_tp_wait_idle(tp);
}

void craft_tp_destroy(craft_threadpool_t* tp)
{
    if (tp == nullptr)
    {
        return;
    }

    craft_tp_shutdown(tp);

    pthread_mutex_lock(&tp->park_mutex);
    tp->shutdown = true;
    pthread_cond_broadcast(&tp->work_cond);
    pthread_mutex_unlock(&tp->park_mutex);

    for (size_t i = 0; i < tp->num_workers; ++i)
    {
        pthread_join(tp->workers[i].thread, nullptr);
    }

    free(tp->workers);
    pthread_cond_destroy(&tp->idle_cond);
    pthread_cond_destroy(&tp->work_cond);
    pthread_mutex_destroy(&tp->park_mutex);
    pthread_mutex_destroy(&tp->global_mutex);
    free(tp);
}

void* craft_future_get(craft_future_t* future)
{
    if (future == nullptr)
    {
        return nullptr;
    }

    pthread_mutex_lock(&future->mutex);
    while (future->state == CRAFT_FUTURE_PENDING)
    {
        pthread_cond_wait(&future->cond, &future->mutex);
    }
    void* res = future->result;
    pthread_mutex_unlock(&future->mutex);
    return res;
}

craft_future_state_t craft_future_get_state(craft_future_t* future)
{
    if (future == nullptr)
    {
        return CRAFT_FUTURE_CANCELLED;
    }

    pthread_mutex_lock(&future->mutex);
    auto st = future->state;
    pthread_mutex_unlock(&future->mutex);
    return st;
}

void craft_future_destroy(craft_future_t* future)
{
    if (future != nullptr)
    {
        craft_future_release(future);
    }
}
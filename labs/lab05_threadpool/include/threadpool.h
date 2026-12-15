#ifndef CRAFT_THREADPOOL_H
#define CRAFT_THREADPOOL_H

#include <stddef.h>
#include <stdint.h>

typedef void*(*craft_task_fn)(void*);

typedef struct craft_future craft_future_t;
typedef struct craft_threadpool craft_threadpool_t;

typedef enum craft_future_state : uint8_t
{
    CRAFT_FUTURE_PENDING = 0,
    CRAFT_FUTURE_READY = 1,
    CRAFT_FUTURE_CANCELLED = 2,
} craft_future_state_t;

/*
 * Creates a work-stealing thread pool with num_workers worker threads.
 * Passing 0 automatically selects the number of online CPU cores.
 * Returns nullptr on allocation or thread-creation failure.
 */
[[nodiscard]] craft_threadpool_t* craft_tp_create(size_t num_workers);

/*
 * Submits a fire-and-forget task to the pool.
 * When called from inside a worker thread of this pool, pushes directly onto
 * that worker's lock-free Chase-Lev deque (falling back to the global queue
 * only if the local deque is full).
 */
[[nodiscard]] bool craft_tp_submit(craft_threadpool_t* tp, craft_task_fn fn, void* arg);

/*
 * Submits a task and returns a Future handle for awaiting its return value.
 * The caller owns one reference and MUST release it via craft_future_destroy().
 */
[[nodiscard]] craft_future_t* craft_tp_submit_future(
    craft_threadpool_t* tp, craft_task_fn fn, void* arg);

/* Blocks the calling thread until all queued and executing tasks have finished. */
void craft_tp_wait_idle(craft_threadpool_t* tp);

/*
 * Gracefully drains all accepted tasks (including nested subtasks spawned by
 * running workers), wakes and joins all worker threads, and frees resources.
 */
void craft_tp_destroy(craft_threadpool_t* tp);

/* Blocks until the associated task completes and returns its void * result. */
[[nodiscard]] void* craft_future_get(craft_future_t* future);

/* Queries the current state of the future without blocking. */
[[nodiscard]] craft_future_state_t craft_future_get_state(craft_future_t* future);

/*
 * Releases the caller's reference to the future. Safe to call either before
 * or after task completion.
 */
void craft_future_destroy(craft_future_t* future);

#endif /* CRAFT_THREADPOOL_H */

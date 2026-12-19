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
    /*
     * Reserved/unused by submitted tasks in the current API (cancellation is not
     * implemented). Also returned by craft_future_get_state(nullptr).
     */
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
 *
 * Lifecycle contract:
 *   - Concurrent submit*() calls racing with craft_tp_shutdown() or the start
 *     of craft_tp_destroy() are synchronized safely via an active-submitter
 *     refcount: once shutdown begins, new external submissions return false and
 *     in-flight external submissions finish before draining completes.
 *   - Callers MUST still ensure no new submit*() call begins concurrently with
 *     or after craft_tp_destroy() frees tp.
 */
[[nodiscard]] bool craft_tp_submit(craft_threadpool_t* tp, craft_task_fn fn, void* arg);

/*
 * Submits a task and returns a Future handle for awaiting its return value.
 * The caller owns one reference and MUST release it via craft_future_destroy().
 * See craft_tp_submit() for the concurrent shutdown/destroy lifecycle contract.
 */
[[nodiscard]] craft_future_t* craft_tp_submit_future(
    craft_threadpool_t* tp, craft_task_fn fn, void* arg);

/*
 * Blocks the calling thread until all queued and executing tasks have finished.
 * Must not be called from inside a worker thread of tp.
 */
void craft_tp_wait_idle(craft_threadpool_t* tp);

/*
 * Idempotently stops accepting new external submissions, waits for in-flight
 * external submit*() calls to complete, and drains all accepted tasks
 * (including nested subtasks spawned by running workers) without freeing tp or
 * joining worker threads. Must not be called from inside a worker thread of tp.
 */
void craft_tp_shutdown(craft_threadpool_t* tp);

/*
 * Calls craft_tp_shutdown(tp), wakes and joins all worker threads, and frees
 * resources. Callers must ensure no new submit*() call begins concurrently with
 * or after craft_tp_destroy() frees tp. Must not be called from inside a worker
 * thread of tp.
 */
void craft_tp_destroy(craft_threadpool_t* tp);

/*
 * Blocks until the associated task completes and returns its void * result.
 * Safe to call concurrently from multiple threads on the same future.
 * Note: nested craft_future_get() calls that wait on unstarted tasks across all
 * workers can exhaust pool threads and deadlock.
 */
[[nodiscard]] void* craft_future_get(craft_future_t* future);

/*
 * Queries the current state of the future without blocking.
 * Returns CRAFT_FUTURE_CANCELLED if future is nullptr.
 */
[[nodiscard]] craft_future_state_t craft_future_get_state(craft_future_t* future);

/*
 * Releases the caller's reference to the future. Safe to call either before
 * or after task completion.
 */
void craft_future_destroy(craft_future_t* future);

#endif /* CRAFT_THREADPOOL_H */
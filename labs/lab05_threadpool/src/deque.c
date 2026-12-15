#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "deque.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

void ws_deque_init(ws_deque_t* d)
{
    if (d == nullptr)
    {
        return;
    }

    atomic_init(&d->top, (int64_t)0);
    atomic_init(&d->bottom, (int64_t)0);

    ws_item_t empty_slot = nullptr;
    for (size_t i = 0; i < WS_DEQUE_CAPACITY; ++i)
    {
        atomic_init(&d->buffer[i], empty_slot);
    }
}

bool ws_deque_push_bottom(ws_deque_t* d, ws_item_t item)
{
    if (d == nullptr)
    {
        return false;
    }

    int64_t b = atomic_load_explicit(&d->bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&d->top, memory_order_acquire);

    if (b - t >= (int64_t)WS_DEQUE_CAPACITY)
    {
        return false;
    }

    size_t idx = (size_t)b & WS_DEQUE_MASK;
    atomic_store_explicit(&d->buffer[idx], item, memory_order_relaxed);

    /*
     * Release store publishes both the item pointer written to buffer[idx] and
     * all non-atomic payload writes done before push_bottom() to any thief that
     * observes the updated bottom with an acquire load.
     */
    atomic_store_explicit(&d->bottom, b + 1, memory_order_release);
    return true;
}

bool ws_deque_pop_bottom(ws_deque_t* d, ws_item_t* out_item)
{
    if (d == nullptr || out_item == nullptr)
    {
        return false;
    }

    int64_t b = atomic_load_explicit(&d->bottom, memory_order_relaxed);
    int64_t t_hint = atomic_load_explicit(&d->top, memory_order_relaxed);

    /*
     * Fast-path empty check: top is monotonically non-decreasing and only the
     * owner modifies bottom. If b <= t_hint, the deque is definitely empty,
     * avoiding an unnecessary seq_cst fence and preventing b - 1 < 0.
     */
    if (b <= t_hint)
    {
        return false;
    }

    b = b - 1;

    /*
     * Store b with release ordering so any earlier push_bottom() remains
     * synchronized with a thief's acquire load of bottom, then issue the
     * seq_cst fence required by Le et al. (2013) to prevent Store-Load
     * reordering between storing bottom and loading top.
     */
    atomic_store_explicit(&d->bottom, b, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);

    int64_t t = atomic_load_explicit(&d->top, memory_order_relaxed);
    if (t <= b)
    {
        size_t idx = (size_t)b & WS_DEQUE_MASK;
        ws_item_t item = atomic_load_explicit(&d->buffer[idx], memory_order_relaxed);

        if (t == b)
        {
            /*
             * Last remaining item: race against concurrent thieves via CAS on top.
             * Regardless of outcome, restore bottom to b + 1 (= top) so the deque
             * returns to the canonical empty state.
             */
            bool won = atomic_compare_exchange_strong_explicit(
                &d->top, &t, t + 1,
                memory_order_seq_cst, memory_order_relaxed);
            atomic_store_explicit(&d->bottom, b + 1, memory_order_relaxed);
            if (!won)
            {
                return false;
            }
        }

        *out_item = item;
        return true;
    }

    /* Deque became empty due to a concurrent steal; restore bottom to empty state. */
    atomic_store_explicit(&d->bottom, b + 1, memory_order_relaxed);
    return false;
}

ws_steal_status_t ws_deque_steal_top(ws_deque_t* d, ws_item_t* out_item)
{
    if (d == nullptr || out_item == nullptr)
    {
        return WS_STEAL_EMPTY;
    }

    int64_t t = atomic_load_explicit(&d->top, memory_order_acquire);

    /*
     * seq_cst fence pairs with pop_bottom()'s seq_cst fence, ensuring that on a
     * single-element deque either the owner sees this thief's CAS on top or this
     * thief observes the owner's decremented bottom.
     */
    atomic_thread_fence(memory_order_seq_cst);

    int64_t b = atomic_load_explicit(&d->bottom, memory_order_acquire);
    if (t < b)
    {
        /*
         * Speculative atomic load from buffer[t & MASK]: even if the owner wraps
         * the ring buffer while this thief is preempted, atomic access avoids any
         * data race and the subsequent CAS on top is guaranteed to fail because
         * top has moved past t.
         */
        size_t idx = (size_t)t & WS_DEQUE_MASK;
        ws_item_t item = atomic_load_explicit(&d->buffer[idx], memory_order_relaxed);

        if (!atomic_compare_exchange_strong_explicit(
            &d->top, &t, t + 1,
            memory_order_seq_cst, memory_order_relaxed))
        {
            return WS_STEAL_ABORT;
        }

        *out_item = item;
        return WS_STEAL_SUCCESS;
    }

    return WS_STEAL_EMPTY;
}

size_t ws_deque_approx_size(const ws_deque_t* d)
{
    if (d == nullptr)
    {
        return 0;
    }

    int64_t b = atomic_load_explicit(&d->bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&d->top, memory_order_relaxed);
    return (b > t) ? (size_t)(b - t) : 0;
}

#ifndef CRAFT_DEQUE_H
#define CRAFT_DEQUE_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef void* ws_item_t;

typedef enum ws_steal_status : uint8_t
{
    WS_STEAL_SUCCESS = 0,
    WS_STEAL_EMPTY = 1,
    WS_STEAL_ABORT = 2,
} ws_steal_status_t;

static constexpr size_t WS_CACHE_LINE_SIZE = 64;
static constexpr size_t WS_DEQUE_CAPACITY = 1'024;
static constexpr size_t WS_DEQUE_MASK = WS_DEQUE_CAPACITY - 1;

static_assert((WS_DEQUE_CAPACITY & (WS_DEQUE_CAPACITY - 1)) == 0);
static_assert(WS_DEQUE_CAPACITY >= 2);

/*
 * Bounded lock-free Chase-Lev work-stealing deque.
 *
 * - Owner thread calls ws_deque_push_bottom() and ws_deque_pop_bottom() (LIFO).
 * - Thief threads call ws_deque_steal_top() concurrently (FIFO).
 * - top, bottom, and buffer are placed on distinct 64-byte cache lines to
 *   eliminate false sharing between the owner and concurrent thieves.
 * - Because alignof(ws_deque_t) == 64 (> alignof(max_align_t)), heap
 *   allocations MUST use aligned_alloc(alignof(ws_deque_t), ...).
 */
typedef struct ws_deque
{
    alignas(WS_CACHE_LINE_SIZE) _Atomic int64_t top;
    alignas(WS_CACHE_LINE_SIZE) _Atomic int64_t bottom;
    alignas(WS_CACHE_LINE_SIZE) _Atomic ws_item_t buffer[WS_DEQUE_CAPACITY];
} ws_deque_t;

static_assert(alignof(ws_deque_t) == WS_CACHE_LINE_SIZE);
static_assert(sizeof(ws_deque_t) % WS_CACHE_LINE_SIZE == 0);
static_assert(offsetof(ws_deque_t, bottom) - offsetof(ws_deque_t, top) >= WS_CACHE_LINE_SIZE);
static_assert(offsetof(ws_deque_t, buffer) - offsetof(ws_deque_t, bottom) >= WS_CACHE_LINE_SIZE);

/* Initializes an empty deque. Must be called before concurrent access begins. */
void ws_deque_init(ws_deque_t* d);

/* Owner-only LIFO push. Returns false if the bounded deque is currently full. */
[[nodiscard]] bool ws_deque_push_bottom(ws_deque_t* d, ws_item_t item);

/* Owner-only LIFO pop. Returns true and stores the popped item in *out_item. */
[[nodiscard]] bool ws_deque_pop_bottom(ws_deque_t* d, ws_item_t* out_item);

/*
 * Multi-thief FIFO steal from the top end of the deque.
 * Returns:
 *   WS_STEAL_SUCCESS - stolen item written to *out_item
 *   WS_STEAL_EMPTY   - deque was observed empty
 *   WS_STEAL_ABORT   - lost CAS race against owner or another thief; caller may retry
 */
[[nodiscard]] ws_steal_status_t ws_deque_steal_top(ws_deque_t* d, ws_item_t* out_item);

/* Approximate number of items currently stored in the deque. */
[[nodiscard]] size_t ws_deque_approx_size(const ws_deque_t* d);

#endif /* CRAFT_DEQUE_H */

#ifndef CRAFT_SHM_RING_H
#define CRAFT_SHM_RING_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

static constexpr uint32_t SHM_RING_MAGIC = 0x5348'4D4CU; // "SHML"
static constexpr uint32_t SHM_RING_VERSION = 1U;
static constexpr uint32_t SHM_RING_CAPACITY = 4'096U;
static constexpr uint32_t SHM_RING_MASK = SHM_RING_CAPACITY - 1U;
static constexpr size_t SHM_CACHE_LINE_SIZE = 64U;
static constexpr size_t SHM_LOG_MSG_MAX = 256U;
static constexpr size_t SHM_NAME_MAX_LEN = 256U;

static_assert(SHM_RING_CAPACITY >= 2U);
static_assert((SHM_RING_CAPACITY & (SHM_RING_CAPACITY - 1U)) == 0U);
static_assert(sizeof(_Atomic
uint64_t
)
==
sizeof
(uint64_t)
);
static_assert(sizeof(_Atomic
uint32_t
)
==
sizeof
(uint32_t)
);

/*
 * Lock-free Vyukov bounded MPSC ring buffer backed by POSIX shared memory.
 *
 * Concurrency & failure model:
 *   - MPSC (single consumer only): multiple threads/processes may call
 *     shm_ring_try_push() concurrently; at most ONE consumer may call
 *     shm_ring_try_pop().
 *   - Producer SIGKILL caveat: if a producer crashes or receives SIGKILL after
 *     advancing enqueue_pos via CAS and before storing slot->sequence = pos + 1,
 *     that slot remains at seq == pos forever and the consumer will stall at
 *     that slot without external lease/timeout recovery.
 *   - Messages with msg_len >= SHM_LOG_MSG_MAX (256 B) are truncated to
 *     SHM_LOG_MSG_MAX - 1 (255 B) and NUL-terminated. Embedded '\0' bytes are
 *     preserved in the ring up to msg_len and sanitized by the daemon writer.
 */

typedef enum ShmLogLevel : uint8_t
{
    SHM_LOG_DEBUG = 0,
    SHM_LOG_INFO = 1,
    SHM_LOG_WARN = 2,
    SHM_LOG_ERROR = 3,
    SHM_LOG_FATAL = 4,
} shm_log_level_t;

static_assert(sizeof(shm_log_level_t) == 1U);

typedef struct
{
    uint64_t timestamp_ns;
    int32_t pid;
    uint8_t level;
    uint8_t reserved;
    uint16_t msg_len;
    char msg[SHM_LOG_MSG_MAX];
} shm_log_entry_t;

static_assert(sizeof(shm_log_entry_t) == 272U);
static_assert(alignof(shm_log_entry_t) == alignof(uint64_t));

typedef struct
{
    alignas(SHM_CACHE_LINE_SIZE) _Atomic uint64_t sequence;
    /* Keep payload on a distinct cache line from sequence to avoid false sharing. */
    alignas(SHM_CACHE_LINE_SIZE) uint64_t timestamp_ns;
    int32_t pid;
    uint8_t level;
    uint8_t reserved;
    uint16_t msg_len;
    char msg[SHM_LOG_MSG_MAX];
} shm_log_slot_t;

static_assert(alignof(shm_log_slot_t) == SHM_CACHE_LINE_SIZE);
static_assert(sizeof(shm_log_slot_t) == 384U);
static_assert(sizeof(shm_log_slot_t) % SHM_CACHE_LINE_SIZE == 0U);
static_assert(offsetof(shm_log_slot_t, sequence) == 0U);
static_assert(offsetof(shm_log_slot_t, timestamp_ns) == SHM_CACHE_LINE_SIZE);

typedef struct
{
    alignas(SHM_CACHE_LINE_SIZE) uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t slot_size;
    _Atomic uint32_t ready;
    uint32_t header_size;
    uint32_t msg_max;
    uint32_t header_reserved;

    alignas(SHM_CACHE_LINE_SIZE) _Atomic uint64_t enqueue_pos;
    alignas(SHM_CACHE_LINE_SIZE) _Atomic uint64_t dequeue_pos;
    alignas(SHM_CACHE_LINE_SIZE) _Atomic uint64_t dropped_count;

    shm_log_slot_t slots[SHM_RING_CAPACITY];
} shm_ring_header_t;

static_assert(alignof(shm_ring_header_t) == SHM_CACHE_LINE_SIZE);
static_assert(offsetof(shm_ring_header_t, enqueue_pos) == SHM_CACHE_LINE_SIZE);
static_assert(offsetof(shm_ring_header_t, dequeue_pos) == 2U * SHM_CACHE_LINE_SIZE);
static_assert(offsetof(shm_ring_header_t, dropped_count) == 3U * SHM_CACHE_LINE_SIZE);
static_assert(offsetof(shm_ring_header_t, slots) == 4U * SHM_CACHE_LINE_SIZE);
static_assert(sizeof(shm_ring_header_t) ==
    4U * SHM_CACHE_LINE_SIZE + (size_t)SHM_RING_CAPACITY * sizeof(shm_log_slot_t));
static_assert(sizeof(shm_ring_header_t) == 1'573'120U);

typedef struct
{
    shm_ring_header_t* header;
    size_t map_size;
    bool is_owner;
    char name[SHM_NAME_MAX_LEN];
} shm_ring_t;

[[nodiscard]] shm_ring_t* shm_ring_create(const char* name);
[[nodiscard]] shm_ring_t* shm_ring_open(const char* name);
void shm_ring_close(shm_ring_t* ring, bool unlink_shm);

[[nodiscard]] bool shm_ring_try_push(shm_ring_t* ring, const shm_log_entry_t* entry);
[[nodiscard]] bool shm_ring_try_pop(shm_ring_t* ring, shm_log_entry_t* out_entry);

[[nodiscard]] uint64_t shm_ring_dropped(const shm_ring_t* ring);
[[nodiscard]] uint64_t shm_ring_pending(const shm_ring_t* ring);

#endif // CRAFT_SHM_RING_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "shm_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static constexpr mode_t SHM_CREATE_MODE = 0660U;
static constexpr uint32_t SHM_OPEN_MAX_RETRIES = 50U;
static constexpr long SHM_RETRY_SLEEP_NS = 1'000'000L; // 1 ms

[[nodiscard]] static bool validate_shm_name(const char* name)
{
    if (name == nullptr || name[0] != '/' || name[1] == '\0')
    {
        return false;
    }
    if (strcmp(name, "/.") == 0 || strcmp(name, "/..") == 0)
    {
        return false;
    }
    if (strchr(name + 1, '/') != nullptr)
    {
        return false;
    }
    return strlen(name) < SHM_NAME_MAX_LEN;
}

static void sleep_briefly()
{
    struct timespec req = {
        .tv_sec = 0,
        .tv_nsec = SHM_RETRY_SLEEP_NS,
    };
    nanosleep(&req, nullptr);
}

[[nodiscard]] shm_ring_t* shm_ring_create(const char* name)
{
    if (!validate_shm_name(name))
    {
        errno = EINVAL;
        return nullptr;
    }

    auto ring = (shm_ring_t*)calloc(1U, sizeof(shm_ring_t));
    if (ring == nullptr)
    {
        return nullptr;
    }

    constexpr size_t map_size = sizeof(shm_ring_header_t);
    auto fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, SHM_CREATE_MODE);
    if (fd < 0)
    {
        auto saved = errno;
        free(ring);
        errno = saved;
        return nullptr;
    }

    if (ftruncate(fd, (off_t)map_size) < 0)
    {
        auto saved = errno;
        close(fd);
        shm_unlink(name);
        free(ring);
        errno = saved;
        return nullptr;
    }

    auto mapped = mmap(
        nullptr, map_size,
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    auto map_errno = errno;
    close(fd);

    if (mapped == MAP_FAILED)
    {
        shm_unlink(name);
        free(ring);
        errno = map_errno;
        return nullptr;
    }

    auto hdr = (shm_ring_header_t*)mapped;
    hdr->magic = SHM_RING_MAGIC;
    hdr->version = SHM_RING_VERSION;
    hdr->capacity = SHM_RING_CAPACITY;
    hdr->slot_size = (uint32_t)sizeof(shm_log_slot_t);
    hdr->header_size = (uint32_t)sizeof(shm_ring_header_t);
    hdr->msg_max = (uint32_t)SHM_LOG_MSG_MAX;
    hdr->header_reserved = 0U;

    /*
     * Rely on POSIX ftruncate() zero-filling newly allocated pages so ready
     * starts at 0U without a non-atomic atomic_init() that would formally race
     * with a concurrent shm_ring_open() polling ready with memory_order_acquire.
     */
    atomic_init(&hdr->enqueue_pos, 0U);
    atomic_init(&hdr->dequeue_pos, 0U);
    atomic_init(&hdr->dropped_count, 0U);

    for (uint64_t i = 0U; i < SHM_RING_CAPACITY; ++i)
    {
        atomic_init(&hdr->slots[i].sequence, i);
        hdr->slots[i].timestamp_ns = 0U;
        hdr->slots[i].pid = 0;
        hdr->slots[i].level = 0U;
        hdr->slots[i].reserved = 0U;
        hdr->slots[i].msg_len = 0U;
        hdr->slots[i].msg[0] = '\0';
    }

    // Publish initialization completion to joining clients.
    atomic_store_explicit(&hdr->ready, 1U, memory_order_release);

    ring->header = hdr;
    ring->map_size = map_size;
    ring->is_owner = true;
    auto name_len = strlen(name);
    memcpy(ring->name, name, name_len + 1U);
    return ring;
}

[[nodiscard]] shm_ring_t* shm_ring_open(const char* name)
{
    if (!validate_shm_name(name))
    {
        errno = EINVAL;
        return nullptr;
    }

    auto ring = (shm_ring_t*)calloc(1U, sizeof(shm_ring_t));
    if (ring == nullptr)
    {
        return nullptr;
    }

    constexpr size_t map_size = sizeof(shm_ring_header_t);
    auto fd = shm_open(name, O_RDWR, 0);
    if (fd < 0)
    {
        auto saved = errno;
        free(ring);
        errno = saved;
        return nullptr;
    }

    struct stat st = {};
    bool size_ok = false;
    for (uint32_t attempt = 0U; attempt < SHM_OPEN_MAX_RETRIES; ++attempt)
    {
        if (fstat(fd, &st) < 0)
        {
            auto saved = errno;
            close(fd);
            free(ring);
            errno = saved;
            return nullptr;
        }
        if (!S_ISREG(st.st_mode))
        {
            close(fd);
            free(ring);
            errno = EINVAL;
            return nullptr;
        }
        if (st.st_size >= (off_t)map_size)
        {
            size_ok = true;
            break;
        }
        if (st.st_size != 0)
        {
            break;
        }
        sleep_briefly();
    }

    if (!size_ok)
    {
        close(fd);
        free(ring);
        errno = EINVAL;
        return nullptr;
    }

    auto mapped = mmap(
        nullptr, map_size,
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    auto map_errno = errno;
    close(fd);

    if (mapped == MAP_FAILED)
    {
        free(ring);
        errno = map_errno;
        return nullptr;
    }

    auto hdr = (shm_ring_header_t*)mapped;
    bool is_ready = false;
    for (uint32_t attempt = 0U; attempt < SHM_OPEN_MAX_RETRIES; ++attempt)
    {
        if (atomic_load_explicit(&hdr->ready, memory_order_acquire) == 1U)
        {
            is_ready = true;
            break;
        }
        sleep_briefly();
    }

    // SHM_RING_MAGIC is non-palindromic under byte-swap, so it also checks endianness.
    if (!is_ready ||
        hdr->magic != SHM_RING_MAGIC ||
        hdr->version != SHM_RING_VERSION ||
        hdr->capacity != SHM_RING_CAPACITY ||
        hdr->slot_size != (uint32_t)sizeof(shm_log_slot_t) ||
        hdr->header_size != (uint32_t)sizeof(shm_ring_header_t) ||
        hdr->msg_max != (uint32_t)SHM_LOG_MSG_MAX)
    {
        munmap(mapped, map_size);
        free(ring);
        errno = EPROTO;
        return nullptr;
    }

    ring->header = hdr;
    ring->map_size = map_size;
    ring->is_owner = false;
    auto name_len = strlen(name);
    memcpy(ring->name, name, name_len + 1U);
    return ring;
}

void shm_ring_close(shm_ring_t* ring, bool unlink_shm)
{
    if (ring == nullptr)
    {
        return;
    }

    if (ring->header != nullptr && ring->map_size > 0U)
    {
        munmap(ring->header, ring->map_size);
        ring->header = nullptr;
    }

    if (unlink_shm && ring->name[0] != '\0')
    {
        shm_unlink(ring->name);
    }

    free(ring);
}

[[nodiscard]] bool shm_ring_try_push(shm_ring_t* ring, const shm_log_entry_t* entry)
{
    if (ring == nullptr || ring->header == nullptr || entry == nullptr)
    {
        return false;
    }

    auto hdr = ring->header;
    auto pos = atomic_load_explicit(&hdr->enqueue_pos, memory_order_relaxed);

    for (;;)
    {
        auto slot = &hdr->slots[pos & SHM_RING_MASK];
        auto seq = atomic_load_explicit(&slot->sequence, memory_order_acquire);
        int64_t diff = (int64_t)(seq - pos);

        if (diff == 0)
        {
            if (atomic_compare_exchange_weak_explicit(
                &hdr->enqueue_pos, &pos, pos + 1U,
                memory_order_relaxed, memory_order_relaxed))
            {
                slot->timestamp_ns = entry->timestamp_ns;
                slot->pid = entry->pid;
                slot->level = entry->level;
                slot->reserved = 0U;

                auto copy_len = entry->msg_len;
                if (copy_len >= SHM_LOG_MSG_MAX)
                {
                    copy_len = (uint16_t)(SHM_LOG_MSG_MAX - 1U);
                }
                slot->msg_len = copy_len;
                if (copy_len > 0U)
                {
                    memcpy(slot->msg, entry->msg, copy_len);
                }
                slot->msg[copy_len] = '\0';

                atomic_store_explicit(&slot->sequence, pos + 1U, memory_order_release);
                return true;
            }
        }
        else if (diff < 0)
        {
            atomic_fetch_add_explicit(&hdr->dropped_count, 1U, memory_order_relaxed);
            return false;
        }
        else
        {
            pos = atomic_load_explicit(&hdr->enqueue_pos, memory_order_relaxed);
        }
    }
}

[[nodiscard]] bool shm_ring_try_pop(shm_ring_t* ring, shm_log_entry_t* out_entry)
{
    if (ring == nullptr || ring->header == nullptr || out_entry == nullptr)
    {
        return false;
    }

    auto hdr = ring->header;
    auto pos = atomic_load_explicit(&hdr->dequeue_pos, memory_order_relaxed);
    auto slot = &hdr->slots[pos & SHM_RING_MASK];
    auto seq = atomic_load_explicit(&slot->sequence, memory_order_acquire);

    if (seq != pos + 1U)
    {
        return false;
    }

    out_entry->timestamp_ns = slot->timestamp_ns;
    out_entry->pid = slot->pid;
    out_entry->level = slot->level;
    out_entry->reserved = 0U;

    auto copy_len = slot->msg_len;
    if (copy_len >= SHM_LOG_MSG_MAX)
    {
        copy_len = (uint16_t)(SHM_LOG_MSG_MAX - 1U);
    }
    out_entry->msg_len = copy_len;
    if (copy_len > 0U)
    {
        memcpy(out_entry->msg, slot->msg, copy_len);
    }
    out_entry->msg[copy_len] = '\0';

    atomic_store_explicit(&hdr->dequeue_pos, pos + 1U, memory_order_relaxed);
    atomic_store_explicit(&slot->sequence, pos + SHM_RING_CAPACITY, memory_order_release);
    return true;
}

[[nodiscard]] uint64_t shm_ring_dropped(const shm_ring_t* ring)
{
    if (ring == nullptr || ring->header == nullptr)
    {
        return 0U;
    }
    return atomic_load_explicit(&ring->header->dropped_count, memory_order_relaxed);
}

[[nodiscard]] uint64_t shm_ring_pending(const shm_ring_t* ring)
{
    if (ring == nullptr || ring->header == nullptr)
    {
        return 0U;
    }
    auto enq = atomic_load_explicit(&ring->header->enqueue_pos, memory_order_acquire);
    auto deq = atomic_load_explicit(&ring->header->dequeue_pos, memory_order_acquire);
    int64_t diff = (int64_t)(enq - deq);
    return (diff > 0) ? (uint64_t)diff : 0U;
}
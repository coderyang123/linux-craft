#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "event_loop.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static constexpr size_t EL_MAX_FD_SLOTS = 1'048'576;
static constexpr int64_t NS_PER_SEC = 1'000'000'000LL;
static constexpr long NS_PER_MS = 1'000'000L;
static constexpr uint32_t MS_PER_SEC = 1'000u;

static_assert(EL_MAX_FD_SLOTS >= EL_INIT_FD_CAP);
static_assert(ATOMIC_BOOL_LOCK_FREE == 2);

typedef struct el_fd_slot
{
    el_event_cb cb;
    void* user_data;
    uint32_t events;
    uint32_t gen;
    bool active;
} el_fd_slot_t;

struct event_loop
{
    int epoll_fd;
    int timer_fd;
    _Atomic bool stop_requested;
    el_fd_slot_t* slots;
    size_t slot_cap;
    struct epoll_event* events;
    el_timer_cb timer_cb;
    void* timer_user_data;
};

static uint64_t pack_fd_gen(int fd, uint32_t gen)
{
    return ((uint64_t)gen << 32) | (uint64_t)(uint32_t)
    fd;
}

static int unpack_fd(uint64_t packed)
{
    return (int)(uint32_t)(packed & 0xFFFF'FFFFu);
}

static uint32_t unpack_gen(uint64_t packed)
{
    return (uint32_t)(packed >> 32);
}

[[nodiscard]] static bool el_ensure_slot(event_loop_t* loop, int fd)
{
    if (fd < 0)
    {
        return false;
    }
    auto idx = (size_t)fd;
    if (idx >= EL_MAX_FD_SLOTS)
    {
        return false;
    }
    if (idx < loop->slot_cap)
    {
        return true;
    }

    auto new_cap = (loop->slot_cap > 0) ? loop->slot_cap : EL_INIT_FD_CAP;
    while (new_cap <= idx)
    {
        if (new_cap >= EL_MAX_FD_SLOTS / 2)
        {
            new_cap = EL_MAX_FD_SLOTS;
            break;
        }
        new_cap *= 2;
    }
    if (new_cap <= idx)
    {
        return false;
    }

    auto grown = (el_fd_slot_t*)realloc(loop->slots, new_cap * sizeof(el_fd_slot_t));
    if (grown == nullptr)
    {
        return false;
    }
    memset(grown + loop->slot_cap, 0, (new_cap - loop->slot_cap) * sizeof(el_fd_slot_t));
    loop->slots = grown;
    loop->slot_cap = new_cap;
    return true;
}

static void on_timerfd_event(int fd, uint32_t, void* user_data)
{
    auto loop = (event_loop_t*)user_data;
    if (loop == nullptr)
    {
        return;
    }

    uint64_t expirations = 0;
    bool fired = false;
    for (;;)
    {
        auto n = read(fd, &expirations, sizeof(expirations));
        if (n == (ssize_t)sizeof(expirations))
        {
            if (expirations > 0)
            {
                fired = true;
            }
            continue;
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        // EAGAIN / EWOULDBLOCK means timerfd counter is fully drained for EPOLLET.
        break;
    }

    if (fired && loop->timer_cb != nullptr)
    {
        loop->timer_cb(loop->timer_user_data);
    }
}

event_loop_t* el_create()
{
    auto loop = (event_loop_t*)calloc(1, sizeof(event_loop_t));
    if (loop == nullptr)
    {
        return nullptr;
    }

    loop->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    loop->timer_fd = -1;
    atomic_init(&loop->stop_requested, false);
    if (loop->epoll_fd < 0)
    {
        free(loop);
        return nullptr;
    }

    loop->slots = (el_fd_slot_t*)calloc(EL_INIT_FD_CAP, sizeof(el_fd_slot_t));
    loop->events = (struct epoll_event*)calloc((size_t)EL_MAX_EVENTS, sizeof(struct epoll_event));
    if (loop->slots == nullptr || loop->events == nullptr)
    {
        el_destroy(loop);
        return nullptr;
    }
    loop->slot_cap = EL_INIT_FD_CAP;
    return loop;
}

void el_destroy(event_loop_t* loop)
{
    if (loop == nullptr)
    {
        return;
    }
    if (loop->timer_fd >= 0)
    {
        close(loop->timer_fd);
        loop->timer_fd = -1;
    }
    if (loop->epoll_fd >= 0)
    {
        close(loop->epoll_fd);
        loop->epoll_fd = -1;
    }
    free(loop->slots);
    free(loop->events);
    free(loop);
}

bool el_add_fd(event_loop_t* loop, int fd, uint32_t events,
               el_event_cb cb, void* user_data)
{
    if (loop == nullptr || fd < 0 || cb == nullptr)
    {
        return false;
    }
    if (!el_ensure_slot(loop, fd))
    {
        return false;
    }

    auto slot = &loop->slots[fd];
    auto next_gen = slot->gen + 1u;

    struct epoll_event ev = {};
    ev.events = events;
    ev.data.u64 = pack_fd_gen(fd, next_gen);

    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0)
    {
        return false;
    }

    slot->cb = cb;
    slot->user_data = user_data;
    slot->events = events;
    slot->gen = next_gen;
    slot->active = true;
    return true;
}

bool el_mod_fd(event_loop_t* loop, int fd, uint32_t events)
{
    if (loop == nullptr || fd < 0 || (size_t)fd >= loop->slot_cap)
    {
        return false;
    }

    auto slot = &loop->slots[fd];
    if (!slot->active)
    {
        return false;
    }

    struct epoll_event ev = {};
    ev.events = events;
    ev.data.u64 = pack_fd_gen(fd, slot->gen);

    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_MOD, fd, &ev) < 0)
    {
        return false;
    }

    slot->events = events;
    return true;
}

bool el_del_fd(event_loop_t* loop, int fd)
{
    if (loop == nullptr || fd < 0 || (size_t)fd >= loop->slot_cap)
    {
        return false;
    }

    auto slot = &loop->slots[fd];
    bool was_active = slot->active;
    slot->active = false;
    slot->cb = nullptr;
    slot->user_data = nullptr;
    slot->events = 0;
    slot->gen += 1u;

    if (!was_active)
    {
        return false;
    }
    return epoll_ctl(loop->epoll_fd, EPOLL_CTL_DEL, fd, nullptr) == 0;
}

bool el_set_periodic_timer(event_loop_t* loop, uint32_t interval_ms,
                           el_timer_cb cb, void* user_data)
{
    if (loop == nullptr || interval_ms == 0 || cb == nullptr)
    {
        return false;
    }

    if (loop->timer_fd >= 0)
    {
        el_del_fd(loop, loop->timer_fd);
        close(loop->timer_fd);
        loop->timer_fd = -1;
    }

    auto tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0)
    {
        return false;
    }

    struct itimerspec its = {};
    its.it_interval.tv_sec = (time_t)(interval_ms / MS_PER_SEC);
    its.it_interval.tv_nsec = (long)(interval_ms % MS_PER_SEC) * NS_PER_MS;
    its.it_value = its.it_interval;

    if (timerfd_settime(tfd, 0, &its, nullptr) < 0)
    {
        close(tfd);
        return false;
    }

    loop->timer_cb = cb;
    loop->timer_user_data = user_data;

    if (!el_add_fd(loop, tfd, EPOLLIN | EPOLLET, on_timerfd_event, loop))
    {
        loop->timer_cb = nullptr;
        loop->timer_user_data = nullptr;
        close(tfd);
        return false;
    }

    loop->timer_fd = tfd;
    return true;
}

int el_run(event_loop_t* loop)
{
    if (loop == nullptr)
    {
        return -1;
    }

    while (!atomic_load_explicit(&loop->stop_requested, memory_order_relaxed))
    {
        auto nfds = epoll_wait(loop->epoll_fd, loop->events, EL_MAX_EVENTS, EL_WAIT_TIMEOUT_MS);
        if (nfds < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            atomic_store_explicit(&loop->stop_requested, true, memory_order_relaxed);
            return -1;
        }

        for (int i = 0;
             i < nfds && !atomic_load_explicit(&loop->stop_requested, memory_order_relaxed);
             ++i)
        {
            auto packed = loop->events[i].data.u64;
            auto fd = unpack_fd(packed);
            auto gen = unpack_gen(packed);

            if (fd < 0 || (size_t)fd >= loop->slot_cap)
            {
                continue;
            }
            auto slot = &loop->slots[fd];
            if (!slot->active || slot->gen != gen || slot->cb == nullptr)
            {
                continue;
            }

            auto cb = slot->cb;
            auto ud = slot->user_data;
            cb(fd, loop->events[i].events, ud);
        }
    }
    return 0;
}

void el_stop(event_loop_t* loop)
{
    if (loop != nullptr)
    {
        atomic_store_explicit(&loop->stop_requested, true, memory_order_relaxed);
    }
}

int64_t el_monotonic_now_ns()
{
    struct timespec ts = {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
    {
        return 0;
    }
    return (int64_t)ts.tv_sec * NS_PER_SEC + (int64_t)ts.tv_nsec;
}
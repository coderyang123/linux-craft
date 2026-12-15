#ifndef CRAFT_REACTOR_EVENT_LOOP_H
#define CRAFT_REACTOR_EVENT_LOOP_H

#include <stddef.h>
#include <stdint.h>
#include <sys/epoll.h>

static constexpr int EL_MAX_EVENTS = 1'024;
static constexpr size_t EL_INIT_FD_CAP = 1'024;
static constexpr int EL_WAIT_TIMEOUT_MS = 250;

static_assert(EL_MAX_EVENTS > 0);
static_assert(EL_INIT_FD_CAP > 0);

typedef struct event_loop event_loop_t;

typedef void (*el_event_cb)(int fd, uint32_t events, void* user_data);
typedef void (*el_timer_cb)(void* user_data);

[[nodiscard]] event_loop_t* el_create();
void el_destroy(event_loop_t* loop);

[[nodiscard]] bool el_add_fd(event_loop_t* loop, int fd, uint32_t events,
                             el_event_cb cb, void* user_data);
[[nodiscard]] bool el_mod_fd(event_loop_t* loop, int fd, uint32_t events);
bool el_del_fd(event_loop_t* loop, int fd);

[[nodiscard]] bool el_set_periodic_timer(event_loop_t* loop, uint32_t interval_ms,
                                         el_timer_cb cb, void* user_data);

[[nodiscard]] int el_run(event_loop_t* loop);
void el_stop(event_loop_t* loop);

[[nodiscard]] int64_t el_monotonic_now_ns();

#endif // CRAFT_REACTOR_EVENT_LOOP_H

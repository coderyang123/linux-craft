#ifndef CRAFT_SHM_LOGGER_H
#define CRAFT_SHM_LOGGER_H

#include "shm_ring.h"

#include <stddef.h>
#include <stdint.h>

typedef struct
{
    shm_ring_t* ring;
} shm_logger_t;

[[nodiscard]] shm_logger_t* shm_logger_connect(const char* shm_name);
void shm_logger_disconnect(shm_logger_t* logger);

/*
 * Enqueues a log record into the shared-memory MPSC ring buffer.
 * Messages with msg_len >= SHM_LOG_MSG_MAX (256 B) are silently truncated to
 * SHM_LOG_MSG_MAX - 1 (255 B) and NUL-terminated. Returns true if enqueued
 * (including when truncated), or false on invalid arguments or full ring.
 */
[[nodiscard]] bool shm_logger_write(
    shm_logger_t* logger,
    shm_log_level_t level,
    const char* msg,
    size_t msg_len);

/*
 * Formats a message via vsnprintf() and forwards it to shm_logger_write().
 * Output >= SHM_LOG_MSG_MAX (256 B) is truncated to 255 B and NUL-terminated;
 * returns true if the truncated message is successfully enqueued.
 */
[[nodiscard]] bool shm_logger_logf(
    shm_logger_t* logger,
    shm_log_level_t level,
    const char* fmt,
    ...);

[[nodiscard]] uint64_t shm_logger_dropped(const shm_logger_t* logger);
[[nodiscard]] const char* shm_logger_level_name(shm_log_level_t level);

#endif // CRAFT_SHM_LOGGER_H
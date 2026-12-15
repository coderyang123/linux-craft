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

[[nodiscard]] bool shm_logger_write(
    shm_logger_t* logger,
    shm_log_level_t level,
    const char* msg,
    size_t msg_len);

[[nodiscard]] bool shm_logger_logf(
    shm_logger_t* logger,
    shm_log_level_t level,
    const char* fmt,
    ...);

[[nodiscard]] uint64_t shm_logger_dropped(const shm_logger_t* logger);
[[nodiscard]] const char* shm_logger_level_name(shm_log_level_t level);

#endif // CRAFT_SHM_LOGGER_H

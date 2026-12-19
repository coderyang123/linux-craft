#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "shm_logger.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static constexpr uint64_t NS_PER_SEC = 1'000'000'000ULL;

[[nodiscard]] static uint64_t current_realtime_ns()
{
    struct timespec ts = {};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0 || ts.tv_sec < 0 || ts.tv_nsec < 0)
    {
        return 0U;
    }
    return (uint64_t)ts.tv_sec * NS_PER_SEC + (uint64_t)ts.tv_nsec;
}

[[nodiscard]] shm_logger_t* shm_logger_connect(const char* shm_name)
{
    if (shm_name == nullptr)
    {
        errno = EINVAL;
        return nullptr;
    }

    auto ring = shm_ring_open(shm_name);
    if (ring == nullptr)
    {
        return nullptr;
    }

    auto logger = (shm_logger_t*)calloc(1U, sizeof(shm_logger_t));
    if (logger == nullptr)
    {
        auto saved = errno;
        shm_ring_close(ring, false);
        errno = saved;
        return nullptr;
    }

    logger->ring = ring;
    return logger;
}

void shm_logger_disconnect(shm_logger_t* logger)
{
    if (logger == nullptr)
    {
        return;
    }
    shm_ring_close(logger->ring, false);
    logger->ring = nullptr;
    free(logger);
}

/* Truncates messages >= SHM_LOG_MSG_MAX (256 B) to 255 B + NUL and enqueues. */
[[nodiscard]] bool shm_logger_write(
    shm_logger_t* logger,
    shm_log_level_t level,
    const char* msg,
    size_t msg_len)
{
    if (logger == nullptr || logger->ring == nullptr)
    {
        return false;
    }
    if (msg == nullptr && msg_len > 0U)
    {
        return false;
    }

    shm_log_entry_t entry = {};
    entry.timestamp_ns = current_realtime_ns();
    entry.pid = (int32_t)getpid();
    entry.level = (uint8_t)level;

    auto clamped_len = (msg_len >= SHM_LOG_MSG_MAX)
                           ? (SHM_LOG_MSG_MAX - 1U)
                           : msg_len;
    entry.msg_len = (uint16_t)clamped_len;
    if (clamped_len > 0U)
    {
        memcpy(entry.msg, msg, clamped_len);
    }
    entry.msg[clamped_len] = '\0';

    return shm_ring_try_push(logger->ring, &entry);
}

/* Truncates formatted output >= SHM_LOG_MSG_MAX (256 B) to 255 B + NUL. */
[[nodiscard]] bool shm_logger_logf(
    shm_logger_t* logger,
    shm_log_level_t level,
    const char* fmt,
    ...)
{
    if (logger == nullptr || logger->ring == nullptr || fmt == nullptr)
    {
        return false;
    }

    char msg_buf[SHM_LOG_MSG_MAX] = {};
    va_list args;
    va_start(args, fmt);
    auto written = vsnprintf(msg_buf, sizeof(msg_buf), fmt, args);
    va_end(args);

    if (written < 0)
    {
        return false;
    }

    auto len = ((size_t)written >= sizeof(msg_buf))
                   ? (sizeof(msg_buf) - 1U)
                   : (size_t)written;
    return shm_logger_write(logger, level, msg_buf, len);
}

[[nodiscard]] uint64_t shm_logger_dropped(const shm_logger_t* logger)
{
    if (logger == nullptr || logger->ring == nullptr)
    {
        return 0U;
    }
    return shm_ring_dropped(logger->ring);
}

[[nodiscard]] const char* shm_logger_level_name(shm_log_level_t level)
{
    switch (level)
    {
    case SHM_LOG_DEBUG:
        return "DEBUG";
    case SHM_LOG_INFO:
        return "INFO";
    case SHM_LOG_WARN:
        return "WARN";
    case SHM_LOG_ERROR:
        return "ERROR";
    case SHM_LOG_FATAL:
        return "FATAL";
    }
    return "UNKNOWN";
}
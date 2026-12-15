#ifndef CRAFT_UTILS_LOG_H
#define CRAFT_UTILS_LOG_H

#include <stdint.h>
#include <stdio.h>

enum CraftLogLevel : uint8_t
{
    CRAFT_LOG_LEVEL_TRACE = 0,
    CRAFT_LOG_LEVEL_DEBUG = 1,
    CRAFT_LOG_LEVEL_INFO = 2,
    CRAFT_LOG_LEVEL_WARN = 3,
    CRAFT_LOG_LEVEL_ERROR = 4,
    CRAFT_LOG_LEVEL_FATAL = 5,
    CRAFT_LOG_LEVEL_OFF = 6,
};

static_assert(sizeof(enum CraftLogLevel) == 1);

void craft_log_set_level(enum CraftLogLevel min_level);

[[nodiscard]] enum CraftLogLevel craft_log_get_level();

void craft_log_set_color(bool enabled);

void craft_log_set_stream(FILE * stream);

[[nodiscard]] const char* craft_log_level_str(enum CraftLogLevel level);

void craft_log_write(
    enum CraftLogLevel level,
    const char* file,
    int line,
    const char* fmt,
    ...
);

#define CRAFT_LOG_TRACE(fmt, ...) \
    craft_log_write(CRAFT_LOG_LEVEL_TRACE, __FILE__, __LINE__, (fmt) __VA_OPT__(,) __VA_ARGS__)

#define CRAFT_LOG_DEBUG(fmt, ...) \
    craft_log_write(CRAFT_LOG_LEVEL_DEBUG, __FILE__, __LINE__, (fmt) __VA_OPT__(,) __VA_ARGS__)

#define CRAFT_LOG_INFO(fmt, ...) \
    craft_log_write(CRAFT_LOG_LEVEL_INFO, __FILE__, __LINE__, (fmt) __VA_OPT__(,) __VA_ARGS__)

#define CRAFT_LOG_WARN(fmt, ...) \
    craft_log_write(CRAFT_LOG_LEVEL_WARN, __FILE__, __LINE__, (fmt) __VA_OPT__(,) __VA_ARGS__)

#define CRAFT_LOG_ERROR(fmt, ...) \
    craft_log_write(CRAFT_LOG_LEVEL_ERROR, __FILE__, __LINE__, (fmt) __VA_OPT__(,) __VA_ARGS__)

#define CRAFT_LOG_FATAL(fmt, ...) \
    craft_log_write(CRAFT_LOG_LEVEL_FATAL, __FILE__, __LINE__, (fmt) __VA_OPT__(,) __VA_ARGS__)

#endif /* CRAFT_UTILS_LOG_H */

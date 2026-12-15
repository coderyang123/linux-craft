#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "craft_utils/log.h"

#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum CraftColorMode : uint8_t
{
    CRAFT_COLOR_AUTO = 0,
    CRAFT_COLOR_OFF = 1,
    CRAFT_COLOR_ON = 2,
};

typedef struct
{
    enum CraftLogLevel min_level;
    enum CraftColorMode color_mode;
    FILE* stream;
} craft_log_state_t;

static craft_log_state_t g_log_state = {
    .min_level = CRAFT_LOG_LEVEL_INFO,
    .color_mode = CRAFT_COLOR_AUTO,
    .stream = nullptr,
};

static constexpr char ANSI_RESET[] = "\033[0m";

static const char* craft_log_level_color(enum CraftLogLevel level)
{
    switch (level)
    {
    case CRAFT_LOG_LEVEL_TRACE:
        return "\033[90m";
    case CRAFT_LOG_LEVEL_DEBUG:
        return "\033[36m";
    case CRAFT_LOG_LEVEL_INFO:
        return "\033[32m";
    case CRAFT_LOG_LEVEL_WARN:
        return "\033[33m";
    case CRAFT_LOG_LEVEL_ERROR:
        return "\033[31m";
    case CRAFT_LOG_LEVEL_FATAL:
        return "\033[1;31m";
    case CRAFT_LOG_LEVEL_OFF:
    default:
        return "";
    }
}

void craft_log_set_level(enum CraftLogLevel min_level)
{
    g_log_state.min_level = min_level;
}

enum CraftLogLevel craft_log_get_level()
{
    return g_log_state.min_level;
}

void craft_log_set_color(bool enabled)
{
    g_log_state.color_mode = enabled ? CRAFT_COLOR_ON : CRAFT_COLOR_OFF;
}

void craft_log_set_stream(FILE* stream)
{
    g_log_state.stream = stream;
}

const char* craft_log_level_str(enum CraftLogLevel level)
{
    switch (level)
    {
    case CRAFT_LOG_LEVEL_TRACE:
        return "TRACE";
    case CRAFT_LOG_LEVEL_DEBUG:
        return "DEBUG";
    case CRAFT_LOG_LEVEL_INFO:
        return "INFO";
    case CRAFT_LOG_LEVEL_WARN:
        return "WARN";
    case CRAFT_LOG_LEVEL_ERROR:
        return "ERROR";
    case CRAFT_LOG_LEVEL_FATAL:
        return "FATAL";
    case CRAFT_LOG_LEVEL_OFF:
        return "OFF";
    default:
        return "UNK";
    }
}

void craft_log_write(
    enum CraftLogLevel level,
    const char* file,
    int line,
    const char* fmt,
    ...
)
{
    if (level < g_log_state.min_level || level >= CRAFT_LOG_LEVEL_OFF || fmt == nullptr)
    {
        return;
    }

    FILE* out = (g_log_state.stream != nullptr) ? g_log_state.stream : stderr;

    bool use_color = false;
    if (g_log_state.color_mode == CRAFT_COLOR_ON)
    {
        use_color = true;
    }
    else if (g_log_state.color_mode == CRAFT_COLOR_AUTO)
    {
        int fd = fileno(out);
        use_color = (fd >= 0) && (isatty(fd) == 1);
    }

    struct timespec ts = {};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
    {
        ts = (struct timespec){};
    }

    struct tm tm_now = {};
    if (localtime_r(&ts.tv_sec, &tm_now) == nullptr)
    {
        tm_now = (struct tm){};
    }

    constexpr size_t TS_BUF_SIZE = 32;
    constexpr long NS_PER_MS = 1'000'000L;
    char ts_buf[TS_BUF_SIZE] = {};
    strftime(ts_buf, sizeof(ts_buf), "%Y-%m-%dT%H:%M:%S", &tm_now);
    auto ms = (int)(ts.tv_nsec / NS_PER_MS);

    const char* base_file = "unknown";
    if (file != nullptr)
    {
        auto slash = strrchr(file, '/');
        base_file = (slash != nullptr) ? (slash + 1) : file;
    }

    flockfile(out);
    if (use_color)
    {
        fprintf(
            out,
            "%s.%03d %s[%-5s]%s %s:%d: ",
            ts_buf,
            ms,
            craft_log_level_color(level),
            craft_log_level_str(level),
            ANSI_RESET,
            base_file,
            line
        );
    }
    else
    {
        fprintf(
            out,
            "%s.%03d [%-5s] %s:%d: ",
            ts_buf,
            ms,
            craft_log_level_str(level),
            base_file,
            line
        );
    }

    va_list args;
    va_start(args);
    vfprintf(out, fmt, args);
    va_end(args);

    fputc('\n', out);
    fflush(out);
    funlockfile(out);
}

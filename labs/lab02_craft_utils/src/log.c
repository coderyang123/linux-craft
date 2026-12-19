#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "craft_utils/log.h"

#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * Milestone 4: 结构化彩色日志器 (craft_log)
 * 任务书：docs/stage02_build/week06_lab02_design_and_debug.md
 * 验收命令：
 *   cmake --build build --target test_craft_utils -j
 *   ctest --test-dir build -R lab02_m4_log --output-on-failure -V
 *
 * 提示：
 *   - 使用文件作用域 static 结构体保存全局状态（min_level、color_mode、stream），
 *     默认级别 CRAFT_LOG_LEVEL_INFO、颜色模式 AUTO、输出流为 nullptr（代表回落到 stderr）。
 *   - 使用 clock_gettime(CLOCK_REALTIME, &ts) + localtime_r(&ts.tv_sec, &tm_now) 生成
 *     ISO-8601 毫秒时间戳，如 2026-12-12T20:15:30.123。
 *   - 彩色模式下前缀格式："%s.%03d %s[%-5s]%s %s:%d: "（例如 INFO 对应 "\033[32m[INFO ]\033[0m"）。
 *   - 无色模式下前缀格式："%s.%03d [%-5s] %s:%d: "。
 *   - 使用 pthread_mutex_t 保护全局状态读写，并覆盖整个写入过程以防 craft_log_set_stream() 与
 *     craft_log_write() 竞争或提前关闭旧流（注意：craft_log_* 不可在信号处理函数中调用）。
 *   - 用 flockfile(out) / funlockfile(out) 包裹整行输出（使用 C23 va_start(args)）并 fflush(out)。
 */

void craft_log_set_level([[maybe_unused]] enum CraftLogLevel min_level)
{
    /* TODO(Milestone 4) */
}

enum CraftLogLevel craft_log_get_level()
{
    /* TODO(Milestone 4) */
    return CRAFT_LOG_LEVEL_OFF;
}

void craft_log_set_color([[maybe_unused]] bool enabled)
{
    /* TODO(Milestone 4) */
}

void craft_log_set_stream([[maybe_unused]] FILE* stream)
{
    /* TODO(Milestone 4) */
}

const char* craft_log_level_str([[maybe_unused]] enum CraftLogLevel level)
{
    /*
     * TODO(Milestone 4):
     *   TRACE / DEBUG / INFO / WARN / ERROR / FATAL / OFF / default("UNK")
     */
    return "";
}

void craft_log_write(
    [[maybe_unused]] enum CraftLogLevel level,
    [[maybe_unused]] const char* file,
    [[maybe_unused]] int line,
    [[maybe_unused]] const char* fmt,
    ...
)
{
    /*
     * TODO(Milestone 4):
     *   1. 级别过滤：level < min_level || level >= CRAFT_LOG_LEVEL_OFF || fmt == nullptr 直接返回。
     *   2. 解析目标流（nullptr 时使用 stderr）和是否启用颜色（AUTO 时检查 isatty(fileno(out)) == 1）。
     *   3. 格式化时间戳（localtime_r 失败或 strftime 返回 0 时回退为 "0000-00-00 00:00:00"）与
     *      文件名 basename（C23 const-preserving strrchr 需 glibc 2.43+，Ubuntu 24.04 glibc 2.39 返回 char*）。
     *   4. 加锁输出前缀 + va_start(args) + vfprintf(out, fmt, args) + va_end(args) + '\n' + fflush + 解锁。
     */
}
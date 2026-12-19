#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "craft_utils/cli.h"
#include "craft_utils/err.h"
#include "craft_utils/log.h"
#include "craft_utils/str.h"
#include "craft_utils/vec.h"

typedef struct
{
    int32_t x;
    int32_t y;
    uint64_t tag;
} craft_test_point_t;

static void test_err()
{
    static_assert(sizeof(enum CraftErr) == 1);

    assert(strcmp(craft_err_str(CRAFT_OK), "ok") == 0);
    assert(strcmp(craft_err_str(CRAFT_ERR_INVALID_ARG), "invalid argument") == 0);
    assert(strcmp(craft_err_str(CRAFT_ERR_NOMEM), "out of memory") == 0);
    assert(strcmp(craft_err_str(CRAFT_ERR_OVERFLOW), "integer or capacity overflow") == 0);
    assert(strcmp(craft_err_str(CRAFT_ERR_OUT_OF_RANGE), "index out of range") == 0);
    assert(strcmp(craft_err_str(CRAFT_ERR_NOT_FOUND), "item not found") == 0);
    assert(strcmp(craft_err_str(CRAFT_ERR_SYNTAX), "syntax error") == 0);
    assert(strcmp(craft_err_str(CRAFT_ERR_IO), "i/o error") == 0);
    assert(strcmp(craft_err_str((enum CraftErr)255), "unknown error") == 0);

    puts("[PASS] test_err");
}

static void test_str()
{
    craft_str_t s = {};
    assert(craft_str_init(nullptr, 16) == CRAFT_ERR_INVALID_ARG);
    assert(craft_str_init(&s, 0) == CRAFT_OK);
    assert(s.data == nullptr);
    assert(s.len == 0);
    assert(s.cap == 0);
    assert(strcmp(craft_str_cstr(&s), "") == 0);
    assert(craft_str_slice_eq(&s, 0, 0, ""));

    assert(craft_str_append(&s, "linux") == CRAFT_OK);
    assert(s.len == 5);
    assert(s.cap >= CRAFT_STR_MIN_CAP);
    assert(strcmp(craft_str_cstr(&s), "linux") == 0);

    assert(craft_str_append(&s, "-craft") == CRAFT_OK);
    assert(strcmp(craft_str_cstr(&s), "linux-craft") == 0);
    assert(craft_str_slice_eq(&s, 0, 5, "linux"));
    assert(craft_str_slice_eq(&s, 6, 5, "craft"));
    assert(!craft_str_slice_eq(&s, 6, 4, "craft"));
    assert(!craft_str_slice_eq(&s, 100, 1, "x"));
    assert(!craft_str_slice_eq(&s, 0, 100, "x"));

    constexpr int PORT = 8'080;
    assert(craft_str_append_fmt(&s, ":%d/%s", PORT, "v1") == CRAFT_OK);
    assert(strcmp(craft_str_cstr(&s), "linux-craft:8080/v1") == 0);

    /* Force multiple capacity doublings */
    constexpr size_t REPEAT = 64;
    for (size_t i = 0; i < REPEAT; ++i)
    {
        assert(craft_str_append_fmt(&s, "[%zu]", i) == CRAFT_OK);
    }
    assert(s.cap > s.len);
    assert(s.data[s.len] == '\0');

    auto cap_before_clear = s.cap;
    craft_str_clear(&s);
    assert(s.len == 0);
    assert(s.cap == cap_before_clear);
    assert(strcmp(craft_str_cstr(&s), "") == 0);

    assert(craft_str_append(&s, nullptr) == CRAFT_ERR_INVALID_ARG);
    assert(craft_str_reserve(&s, SIZE_MAX) == CRAFT_ERR_OVERFLOW);

    /* Idempotent free */
    craft_str_free(&s);
    assert(s.data == nullptr && s.len == 0 && s.cap == 0);
    craft_str_free(&s);

    /* craft_str_from_cstr */
    craft_str_t s2 = {};
    assert(craft_str_from_cstr(nullptr, "x") == CRAFT_ERR_INVALID_ARG);
    assert(craft_str_from_cstr(&s2, nullptr) == CRAFT_ERR_INVALID_ARG);
    assert(craft_str_from_cstr(&s2, "modern-c23") == CRAFT_OK);
    assert(s2.len == 10);
    assert(strcmp(craft_str_cstr(&s2), "modern-c23") == 0);
    craft_str_free(&s2);

    /* init_cap > 0 */
    craft_str_t si = {};
    assert(craft_str_init(&si, 64) == CRAFT_OK);
    assert(si.data != nullptr);
    assert(si.len == 0);
    assert(si.cap >= 65);
    assert(si.data[0] == '\0');
    craft_str_free(&si);

    /* Binary embedded NUL bytes */
    craft_str_t sb = {};
    const char bin_payload[] = {'a', '\0', 'b', '\0', 'c'};
    assert(craft_str_init(&sb, 0) == CRAFT_OK);
    assert(craft_str_append_n(&sb, nullptr, 1) == CRAFT_ERR_INVALID_ARG);
    assert(craft_str_append_n(&sb, nullptr, 0) == CRAFT_OK);
    assert(craft_str_append_n(&sb, bin_payload, sizeof(bin_payload)) == CRAFT_OK);
    assert(sb.len == sizeof(bin_payload));
    assert(memcmp(sb.data, bin_payload, sizeof(bin_payload)) == 0);
    assert(sb.data[sb.len] == '\0');
    craft_str_free(&sb);

    /* slice_eq overflow guards */
    assert(!craft_str_slice_eq(&s2, SIZE_MAX, 1, "x"));
    assert(!craft_str_slice_eq(&s2, 1, SIZE_MAX, "x"));

    /* append_fmt empty output */
    craft_str_t sa = {};
    assert(craft_str_from_cstr(&sa, "abc") == CRAFT_OK);
    assert(craft_str_append_fmt(&sa, "%s", "") == CRAFT_OK);
    assert(sa.len == 3);
    assert(strcmp(craft_str_cstr(&sa), "abc") == 0);

    /* Self-append forcing multiple reallocations */
    for (int i = 0; i < 6; ++i)
    {
        auto prev_len = sa.len;
        assert(craft_str_append_n(&sa, sa.data, prev_len) == CRAFT_OK);
        assert(sa.len == prev_len * 2);
    }
    assert(sa.len == 3 * 64);
    assert(sa.data[sa.len] == '\0');

    /* Self-referencing append_fmt (short stack buffer and long heap buffer >= 256) */
    assert(craft_str_append_fmt(&sa, "|%s", craft_str_cstr(&sa)) == CRAFT_OK);
    assert(sa.len == (3 * 64) * 2 + 1);
    assert(sa.data[3 * 64] == '|');
    assert(memcmp(sa.data, sa.data + (3 * 64) + 1, 3 * 64) == 0);
    craft_str_clear(&sa);
    assert(craft_str_append(&sa, "hi") == CRAFT_OK);
    assert(craft_str_append_fmt(&sa, "[%s]", craft_str_cstr(&sa)) == CRAFT_OK);
    assert(strcmp(craft_str_cstr(&sa), "hi[hi]") == 0);
    craft_str_free(&sa);

    puts("[PASS] test_str");
}

static void test_vec()
{
    craft_vec_t ints = {};
    assert(craft_vec_init(nullptr, sizeof(int), 4) == CRAFT_ERR_INVALID_ARG);
    assert(craft_vec_init(&ints, 0, 4) == CRAFT_ERR_INVALID_ARG);
    assert(CRAFT_VEC_INIT(&ints, int, 0) == CRAFT_OK);
    assert(craft_vec_len(&ints) == 0);

    /* Foreach on empty vector must be a safe no-op */
    size_t empty_visits = 0;
    CRAFT_VEC_FOREACH(int, it, &ints)
    {
        assert(it != nullptr);
        empty_visits += 1;
    }
    assert(empty_visits == 0);

    /* Push scalars (variables + literals) across capacity doublings */
    constexpr int COUNT = 100;
    for (int i = 0; i < COUNT; ++i)
    {
        assert(CRAFT_VEC_PUSH(&ints, i * 2) == CRAFT_OK);
    }
    assert(craft_vec_len(&ints) == (size_t)COUNT);

    int sum = 0;
    CRAFT_VEC_FOREACH(int, it, &ints)
    {
        sum += *it;
    }
    assert(sum == (COUNT - 1) * COUNT);

    /* Element access, const access, set, pop */
    auto p10 = CRAFT_VEC_AT(&ints, int, 10);
    assert(p10 != nullptr && *p10 == 20);
    assert(CRAFT_VEC_SET(&ints, 10, 999) == CRAFT_OK);

    const craft_vec_t* c_ints = &ints;
    auto cp10 = CRAFT_VEC_AT_CONST(c_ints, int, 10);
    assert(cp10 != nullptr && *cp10 == 999);

    /* Type-width mismatch and bounds checks */
    double wrong_type = 3.14;
    assert(CRAFT_VEC_PUSH(&ints, wrong_type) == CRAFT_ERR_INVALID_ARG);
    assert(craft_vec_push(&ints, nullptr) == CRAFT_ERR_INVALID_ARG);
    assert(CRAFT_VEC_AT(&ints, double, 0) == nullptr);
    assert(CRAFT_VEC_AT(&ints, int, 1'000) == nullptr);
    assert(CRAFT_VEC_AT_CONST(c_ints, double, 0) == nullptr);
    assert(CRAFT_VEC_AT_CONST(c_ints, int, 1'000) == nullptr);
    assert(craft_vec_set_sized(&ints, 1'000, &sum, sizeof(int)) == CRAFT_ERR_OUT_OF_RANGE);
    assert(craft_vec_set_sized(&ints, 0, &wrong_type, sizeof(double)) == CRAFT_ERR_INVALID_ARG);
    assert(craft_vec_set_sized(&ints, 0, &sum, 0) == CRAFT_ERR_INVALID_ARG);
    assert(craft_vec_reserve(&ints, SIZE_MAX) == CRAFT_ERR_OVERFLOW);

    /* init_cap * elem_size overflow */
    craft_vec_t ov = {};
    assert(craft_vec_init(&ov, sizeof(uint64_t), (SIZE_MAX / sizeof(uint64_t)) + 1)
        == CRAFT_ERR_OVERFLOW);

    int popped = 0;
    assert(CRAFT_VEC_POP(&ints, &popped) == CRAFT_OK);
    assert(popped == (COUNT - 1) * 2);
    assert(craft_vec_len(&ints) == (size_t)(COUNT - 1));
    assert(CRAFT_VEC_POP(&ints, &wrong_type) == CRAFT_ERR_INVALID_ARG);
    assert(craft_vec_pop(&ints, nullptr) == CRAFT_OK);
    assert(CRAFT_VEC_POP(&ints, nullptr) == CRAFT_OK);
    assert(CRAFT_VEC_POP(&ints, NULL) == CRAFT_OK);
    assert(CRAFT_VEC_POP((craft_vec_t*)nullptr, nullptr) == CRAFT_ERR_INVALID_ARG);
    assert(craft_vec_len(&ints) == (size_t)(COUNT - 4));

    auto cap_before_clear = ints.cap;
    craft_vec_clear(&ints);
    assert(craft_vec_len(&ints) == 0);
    assert(ints.cap == cap_before_clear);
    assert(craft_vec_at(&ints, 0) == nullptr);
    assert(CRAFT_VEC_POP(&ints, &popped) == CRAFT_ERR_OUT_OF_RANGE);
    craft_vec_free(&ints);
    craft_vec_free(&ints);

    /* Self-push across realloc and self-set overlap safety */
    craft_vec_t sp = {};
    assert(CRAFT_VEC_INIT(&sp, int, 4) == CRAFT_OK);
    for (int i = 0; i < (int)sp.cap; ++i)
    {
        assert(CRAFT_VEC_PUSH(&sp, 100 + i) == CRAFT_OK);
    }
    auto full_cap = sp.cap;
    assert(craft_vec_push_sized(&sp, craft_vec_at(&sp, 0), sizeof(int)) == CRAFT_OK);
    assert(sp.cap > full_cap);
    auto last_sp = CRAFT_VEC_AT(&sp, int, sp.len - 1);
    assert(last_sp != nullptr && *last_sp == 100);
    assert(craft_vec_set_sized(&sp, 0, craft_vec_at(&sp, 0), sizeof(int)) == CRAFT_OK);
    assert(*CRAFT_VEC_AT(&sp, int, 0) == 100);
    craft_vec_free(&sp);

    /* Struct vector test (exercises C23 typeof_unqual array compound literal) */
    craft_vec_t pts = {};
    assert(CRAFT_VEC_INIT(&pts, craft_test_point_t, 2) == CRAFT_OK);
    const craft_test_point_t pt0 = {.x = 10, .y = 20, .tag = 1'001};
    craft_test_point_t pt1 = {.x = -5, .y = 42, .tag = 2'002};
    assert(CRAFT_VEC_PUSH(&pts, pt0) == CRAFT_OK);
    assert(CRAFT_VEC_PUSH(&pts, pt1) == CRAFT_OK);
    assert(CRAFT_VEC_PUSH(&pts, ((craft_test_point_t){.x = 7, .y = 8, .tag = 3'003})) == CRAFT_OK);
    assert(craft_vec_len(&pts) == 3);

    auto p2 = CRAFT_VEC_AT(&pts, craft_test_point_t, 2);
    assert(p2 != nullptr && p2->x == 7 && p2->y == 8 && p2->tag == 3'003);
    craft_vec_free(&pts);

    /* Pointer vector test (exercises typeof(const char *) in FOREACH) */
    craft_vec_t names = {};
    assert(CRAFT_VEC_INIT(&names, const char *, 2) == CRAFT_OK);
    const char* n0 = "err";
    const char* n1 = "str";
    const char* n2 = "vec";
    assert(CRAFT_VEC_PUSH(&names, n0) == CRAFT_OK);
    assert(CRAFT_VEC_PUSH(&names, n1) == CRAFT_OK);
    assert(CRAFT_VEC_PUSH(&names, n2) == CRAFT_OK);

    size_t name_count = 0;
    CRAFT_VEC_FOREACH(const char *, name_ptr, &names)
    {
        assert(*name_ptr != nullptr);
        name_count += 1;
    }
    assert(name_count == 3);
    craft_vec_free(&names);

    puts("[PASS] test_vec");
}

typedef struct
{
    FILE* stream_a;
    FILE* stream_b;
} log_race_ctx_t;

static void* log_writer_thread(void* arg)
{
    [[maybe_unused]] auto unused = arg;
    for (int i = 0; i < 64; ++i)
    {
        CRAFT_LOG_INFO("concurrent write %d", i);
    }
    return nullptr;
}

static void* log_switcher_thread(void* arg)
{
    auto ctx = (const log_race_ctx_t*)arg;
    for (int i = 0; i < 64; ++i)
    {
        craft_log_set_stream((i % 2 == 0) ? ctx->stream_a : ctx->stream_b);
    }
    return nullptr;
}

static void test_log()
{
    constexpr size_t LOG_BUF_SIZE = 4'096;

    /* Check level_str for every enum value plus invalid enum */
    assert(strcmp(craft_log_level_str(CRAFT_LOG_LEVEL_TRACE), "TRACE") == 0);
    assert(strcmp(craft_log_level_str(CRAFT_LOG_LEVEL_DEBUG), "DEBUG") == 0);
    assert(strcmp(craft_log_level_str(CRAFT_LOG_LEVEL_INFO), "INFO") == 0);
    assert(strcmp(craft_log_level_str(CRAFT_LOG_LEVEL_WARN), "WARN") == 0);
    assert(strcmp(craft_log_level_str(CRAFT_LOG_LEVEL_ERROR), "ERROR") == 0);
    assert(strcmp(craft_log_level_str(CRAFT_LOG_LEVEL_FATAL), "FATAL") == 0);
    assert(strcmp(craft_log_level_str(CRAFT_LOG_LEVEL_OFF), "OFF") == 0);
    assert(strcmp(craft_log_level_str((enum CraftLogLevel)99), "UNK") == 0);

    /* Verify default CRAFT_COLOR_AUTO disables ANSI codes on non-TTY streams */
    FILE* auto_stream = tmpfile();
    assert(auto_stream != nullptr);
    craft_log_set_stream(auto_stream);
    craft_log_set_level(CRAFT_LOG_LEVEL_INFO);
    CRAFT_LOG_INFO("auto non-tty check");
    assert(fseek(auto_stream, 0, SEEK_SET) == 0);
    char auto_buf[LOG_BUF_SIZE] = {};
    auto auto_n = fread(auto_buf, 1, sizeof(auto_buf) - 1, auto_stream);
    auto_buf[auto_n] = '\0';
    fclose(auto_stream);
    assert(strstr(auto_buf, "auto non-tty check") != nullptr);
    assert(strstr(auto_buf, "\033[") == nullptr);

    char plain_buf[LOG_BUF_SIZE] = {};
    FILE* mem_stream = fmemopen(plain_buf, sizeof(plain_buf) - 1, "w");
    assert(mem_stream != nullptr);

    craft_log_set_stream(mem_stream);
    craft_log_set_color(false);
    craft_log_set_level(CRAFT_LOG_LEVEL_WARN);
    assert(craft_log_get_level() == CRAFT_LOG_LEVEL_WARN);

    /* Filtered out */
    CRAFT_LOG_TRACE("trace hidden");
    CRAFT_LOG_DEBUG("debug hidden");
    CRAFT_LOG_INFO("info hidden %d", 123);

    /* Emitted (both with args and without args via C23 __VA_OPT__) */
    CRAFT_LOG_WARN("low memory watermark");
    CRAFT_LOG_ERROR("failed to bind port %d", 8'080);
    CRAFT_LOG_FATAL("fatal crash");
    craft_log_write(CRAFT_LOG_LEVEL_ERROR, nullptr, 42, "null file ok");
    craft_log_write(CRAFT_LOG_LEVEL_ERROR, __FILE__, __LINE__, nullptr);

    /* TRACE/DEBUG emission and OFF suppression */
    craft_log_set_level(CRAFT_LOG_LEVEL_TRACE);
    CRAFT_LOG_TRACE("trace visible");
    CRAFT_LOG_DEBUG("debug visible");
    craft_log_set_level(CRAFT_LOG_LEVEL_OFF);
    CRAFT_LOG_FATAL("fatal suppressed");

    fclose(mem_stream);

    assert(strstr(plain_buf, "hidden") == nullptr);
    assert(strstr(plain_buf, "suppressed") == nullptr);
    assert(strstr(plain_buf, "[WARN ]") != nullptr);
    assert(strstr(plain_buf, "low memory watermark") != nullptr);
    assert(strstr(plain_buf, "[ERROR]") != nullptr);
    assert(strstr(plain_buf, "failed to bind port 8080") != nullptr);
    assert(strstr(plain_buf, "[FATAL]") != nullptr);
    assert(strstr(plain_buf, "fatal crash") != nullptr);
    assert(strstr(plain_buf, "unknown:42: null file ok") != nullptr);
    assert(strstr(plain_buf, "[TRACE]") != nullptr);
    assert(strstr(plain_buf, "trace visible") != nullptr);
    assert(strstr(plain_buf, "[DEBUG]") != nullptr);
    assert(strstr(plain_buf, "debug visible") != nullptr);
    assert(strstr(plain_buf, "test_utils.c:") != nullptr);
    assert(strstr(plain_buf, "\033[") == nullptr);
    /* Verify ISO-8601 'T' separator exists in timestamp prefix */
    assert(strchr(plain_buf, 'T') != nullptr);

    /* Verify ANSI color output */
    char color_buf[LOG_BUF_SIZE] = {};
    FILE* color_stream = fmemopen(color_buf, sizeof(color_buf) - 1, "w");
    assert(color_stream != nullptr);
    craft_log_set_stream(color_stream);
    craft_log_set_color(true);
    craft_log_set_level(CRAFT_LOG_LEVEL_INFO);
    CRAFT_LOG_INFO("colored boot ok");
    fclose(color_stream);

    assert(strstr(color_buf, "\033[32m[INFO ]\033[0m") != nullptr);
    assert(strstr(color_buf, "colored boot ok") != nullptr);

    /* Concurrent set_stream / write smoke test */
    FILE* race_a = tmpfile();
    FILE* race_b = tmpfile();
    assert(race_a != nullptr && race_b != nullptr);
    log_race_ctx_t race_ctx = {.stream_a = race_a, .stream_b = race_b};
    craft_log_set_stream(race_a);
    craft_log_set_color(false);
    craft_log_set_level(CRAFT_LOG_LEVEL_INFO);
    pthread_t writer_tid = {};
    pthread_t switcher_tid = {};
    assert(pthread_create(&writer_tid, nullptr, log_writer_thread, nullptr) == 0);
    assert(pthread_create(&switcher_tid, nullptr, log_switcher_thread, &race_ctx) == 0);
    assert(pthread_join(writer_tid, nullptr) == 0);
    assert(pthread_join(switcher_tid, nullptr) == 0);
    craft_log_set_stream(nullptr);
    fclose(race_a);
    fclose(race_b);

    /* Restore default stderr stream */
    craft_log_set_stream(nullptr);
    craft_log_set_color(false);
    craft_log_set_level(CRAFT_LOG_LEVEL_INFO);

    puts("[PASS] test_log");
}

static void test_cli()
{
    craft_cli_opt_t opts[] = {
        {.short_name = 'p', .long_name = "port", .kind = CRAFT_CLI_VALUE},
        {.short_name = 'h', .long_name = "host", .kind = CRAFT_CLI_VALUE},
        {.short_name = 'v', .long_name = "verbose", .kind = CRAFT_CLI_FLAG},
        {.short_name = '\0', .long_name = "dry-run", .kind = CRAFT_CLI_FLAG},
    };
    constexpr size_t OPT_COUNT = sizeof(opts) / sizeof(opts[0]);

    char* argv_ok[] = {
        (char[]){"craft-kv"},
        (char[]){"-p"},
        (char[]){"6379"},
        (char[]){"--host=127.0.0.1"},
        (char[]){"--verbose"},
        (char[]){"node1"},
        (char[]){"--"},
        (char[]){"--not-an-option"},
    };
    constexpr int ARGC_OK = (int)(sizeof(argv_ok) / sizeof(argv_ok[0]));

    craft_cli_result_t res = {};
    assert(craft_cli_parse(ARGC_OK, argv_ok, opts, OPT_COUNT, &res) == CRAFT_OK);
    assert(res.error_arg == nullptr);
    assert(strcmp(craft_cli_get_value(opts, OPT_COUNT, "port", "0"), "6379") == 0);
    assert(strcmp(craft_cli_get_value(opts, OPT_COUNT, "host", ""), "127.0.0.1") == 0);
    assert(craft_cli_has_flag(opts, OPT_COUNT, "verbose"));
    assert(!craft_cli_has_flag(opts, OPT_COUNT, "dry-run"));
    assert(res.positional_count == 2);
    assert(strcmp(res.positionals[0], "node1") == 0);
    assert(strcmp(res.positionals[1], "--not-an-option") == 0);

    /* Unknown option -> CRAFT_ERR_NOT_FOUND, preserving previous parsed state */
    char* argv_unknown[] = {(char[]){"craft-kv"}, (char[]){"--unknown"}};
    assert(craft_cli_parse(2, argv_unknown, opts, OPT_COUNT, &res) == CRAFT_ERR_NOT_FOUND);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "--unknown") == 0);
    assert(craft_cli_has_flag(opts, OPT_COUNT, "verbose"));
    assert(strcmp(craft_cli_get_value(opts, OPT_COUNT, "port", "0"), "6379") == 0);
    assert(res.positional_count == 2);

    /* Missing option value -> CRAFT_ERR_SYNTAX */
    char* argv_missing[] = {(char[]){"craft-kv"}, (char[]){"-p"}};
    assert(craft_cli_parse(2, argv_missing, opts, OPT_COUNT, &res) == CRAFT_ERR_SYNTAX);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "-p") == 0);

    /* Flag assigned a value or bundled -> CRAFT_ERR_SYNTAX */
    char* argv_flag_val[] = {(char[]){"craft-kv"}, (char[]){"--verbose=1"}};
    assert(craft_cli_parse(2, argv_flag_val, opts, OPT_COUNT, &res) == CRAFT_ERR_SYNTAX);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "--verbose=1") == 0);

    char* argv_short_flag_val[] = {(char[]){"craft-kv"}, (char[]){"-v=1"}};
    assert(craft_cli_parse(2, argv_short_flag_val, opts, OPT_COUNT, &res) == CRAFT_ERR_SYNTAX);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "-v=1") == 0);

    char* argv_bundled_flag[] = {(char[]){"craft-kv"}, (char[]){"-vf"}};
    assert(craft_cli_parse(2, argv_bundled_flag, opts, OPT_COUNT, &res) == CRAFT_ERR_SYNTAX);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "-vf") == 0);

    /* Alternate value spellings, duplicate override, short flag, bare "-", "--" alone */
    char* argv_forms[] = {
        (char[]){"craft-kv"},
        (char[]){"--port"},
        (char[]){"7000"},
        (char[]){"-p=7001"},
        (char[]){"-p7002"},
        (char[]){"-h"},
        (char[]){"localhost"},
        (char[]){"-v"},
        (char[]){"-"},
        (char[]){"--"},
    };
    constexpr int ARGC_FORMS = (int)(sizeof(argv_forms) / sizeof(argv_forms[0]));
    assert(craft_cli_parse(ARGC_FORMS, argv_forms, opts, OPT_COUNT, &res) == CRAFT_OK);
    assert(strcmp(craft_cli_get_value(opts, OPT_COUNT, "port", "0"), "7002") == 0);
    assert(strcmp(craft_cli_get_value(opts, OPT_COUNT, "host", ""), "localhost") == 0);
    assert(craft_cli_has_flag(opts, OPT_COUNT, "verbose"));
    assert(res.positional_count == 1);
    assert(strcmp(res.positionals[0], "-") == 0);

    /* "--" alone */
    char* argv_dashdash[] = {(char[]){"craft-kv"}, (char[]){"--"}};
    assert(craft_cli_parse(2, argv_dashdash, opts, OPT_COUNT, &res) == CRAFT_OK);
    assert(res.positional_count == 0);

    /* "--=val" -> CRAFT_ERR_NOT_FOUND */
    char* argv_empty_long[] = {(char[]){"craft-kv"}, (char[]){"--=val"}};
    assert(craft_cli_parse(2, argv_empty_long, opts, OPT_COUNT, &res) == CRAFT_ERR_NOT_FOUND);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "--=val") == 0);

    /* Positional overflow */
    char item_arg[] = "item";
    char* argv_pos[CRAFT_CLI_MAX_POSITIONALS + 2] = {};
    argv_pos[0] = (char[]){"craft-kv"};
    for (size_t i = 0; i < CRAFT_CLI_MAX_POSITIONALS + 1; ++i)
    {
        argv_pos[i + 1] = item_arg;
    }
    assert(craft_cli_parse((int)(CRAFT_CLI_MAX_POSITIONALS + 2), argv_pos, opts, OPT_COUNT, &res)
        == CRAFT_ERR_OVERFLOW);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "item") == 0);

    /* Fallback default value when option is absent */
    char* argv_empty[] = {(char[]){"craft-kv"}};
    assert(craft_cli_parse(1, argv_empty, opts, OPT_COUNT, &res) == CRAFT_OK);
    assert(strcmp(craft_cli_get_value(opts, OPT_COUNT, "port", "8080"), "8080") == 0);

    /* Boundary contracts: result == nullptr, opts == nullptr, argc == 0, argv == nullptr, argv[i] == nullptr */
    assert(craft_cli_parse(ARGC_OK, argv_ok, opts, OPT_COUNT, nullptr) == CRAFT_OK);
    assert(craft_cli_parse(1, argv_empty, nullptr, 0, &res) == CRAFT_OK);
    assert(craft_cli_parse(1, argv_empty, nullptr, 1, &res) == CRAFT_ERR_INVALID_ARG);
    assert(craft_cli_parse(0, nullptr, opts, OPT_COUNT, &res) == CRAFT_OK);
    assert(craft_cli_parse(1, nullptr, opts, OPT_COUNT, &res) == CRAFT_ERR_INVALID_ARG);
    char* argv_null_elem[] = {(char[]){"craft-kv"}, nullptr};
    assert(craft_cli_parse(2, argv_null_elem, opts, OPT_COUNT, &res) == CRAFT_ERR_INVALID_ARG);
    assert(craft_cli_parse(-1, argv_empty, opts, OPT_COUNT, &res) == CRAFT_ERR_INVALID_ARG);

    puts("[PASS] test_cli");
}

static bool should_run(const char* filter, const char* name)
{
    return (filter == nullptr) || (strcmp(filter, "all") == 0) || (strcmp(filter, name) == 0);
}

int main(int argc, char* argv[])
{
    const char* filter = (argc > 1) ? argv[1] : "all";
    bool ran_any = false;

    printf("=== Running lab02_craft_utils Unit Tests (C23, filter=%s) ===\n", filter);
    if (should_run(filter, "err"))
    {
        test_err();
        ran_any = true;
    }
    if (should_run(filter, "str"))
    {
        test_str();
        ran_any = true;
    }
    if (should_run(filter, "vec"))
    {
        test_vec();
        ran_any = true;
    }
    if (should_run(filter, "log"))
    {
        test_log();
        ran_any = true;
    }
    if (should_run(filter, "cli"))
    {
        test_cli();
        ran_any = true;
    }

    if (!ran_any)
    {
        fprintf(stderr, "Unknown test filter '%s'. Expected: err | str | vec | log | cli | all\n", filter);
        return 2;
    }

    puts("=== ALL SELECTED lab02_craft_utils TESTS PASSED ===");
    return 0;
}
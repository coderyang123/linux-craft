#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#undef NDEBUG
#include <assert.h>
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
    assert(craft_str_from_cstr(&s2, "modern-c23") == CRAFT_OK);
    assert(s2.len == 10);
    assert(strcmp(craft_str_cstr(&s2), "modern-c23") == 0);
    craft_str_free(&s2);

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
    assert(CRAFT_VEC_AT(&ints, double, 0) == nullptr);
    assert(CRAFT_VEC_AT(&ints, int, 1'000) == nullptr);
    assert(craft_vec_reserve(&ints, SIZE_MAX) == CRAFT_ERR_OVERFLOW);

    int popped = 0;
    assert(CRAFT_VEC_POP(&ints, &popped) == CRAFT_OK);
    assert(popped == (COUNT - 1) * 2);
    assert(craft_vec_len(&ints) == (size_t)(COUNT - 1));

    craft_vec_clear(&ints);
    assert(craft_vec_len(&ints) == 0);
    assert(CRAFT_VEC_POP(&ints, &popped) == CRAFT_ERR_OUT_OF_RANGE);
    craft_vec_free(&ints);
    craft_vec_free(&ints);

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

static void test_log()
{
    constexpr size_t LOG_BUF_SIZE = 4'096;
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

    fclose(mem_stream);

    assert(strstr(plain_buf, "hidden") == nullptr);
    assert(strstr(plain_buf, "[WARN ]") != nullptr);
    assert(strstr(plain_buf, "low memory watermark") != nullptr);
    assert(strstr(plain_buf, "[ERROR]") != nullptr);
    assert(strstr(plain_buf, "failed to bind port 8080") != nullptr);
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
        "craft-kv",
        "-p",
        "6379",
        "--host=127.0.0.1",
        "--verbose",
        "node1",
        "--",
        "--not-an-option",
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

    /* Unknown option -> CRAFT_ERR_NOT_FOUND */
    char* argv_unknown[] = {"craft-kv", "--unknown"};
    assert(craft_cli_parse(2, argv_unknown, opts, OPT_COUNT, &res) == CRAFT_ERR_NOT_FOUND);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "--unknown") == 0);

    /* Missing option value -> CRAFT_ERR_SYNTAX */
    char* argv_missing[] = {"craft-kv", "-p"};
    assert(craft_cli_parse(2, argv_missing, opts, OPT_COUNT, &res) == CRAFT_ERR_SYNTAX);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "-p") == 0);

    /* Flag assigned a value -> CRAFT_ERR_SYNTAX */
    char* argv_flag_val[] = {"craft-kv", "--verbose=1"};
    assert(craft_cli_parse(2, argv_flag_val, opts, OPT_COUNT, &res) == CRAFT_ERR_SYNTAX);
    assert(res.error_arg != nullptr && strcmp(res.error_arg, "--verbose=1") == 0);

    /* Fallback default value when option is absent */
    char* argv_empty[] = {"craft-kv"};
    assert(craft_cli_parse(1, argv_empty, opts, OPT_COUNT, &res) == CRAFT_OK);
    assert(strcmp(craft_cli_get_value(opts, OPT_COUNT, "port", "8080"), "8080") == 0);

    /* Invalid argc */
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

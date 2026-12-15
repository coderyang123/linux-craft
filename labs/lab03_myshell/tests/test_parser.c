#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "parser.h"
#include "shell.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_passed = 0;
static int g_failed = 0;

static void check_impl(bool cond, const char* expr, const char* test_name,
                       int line)
{
    if (cond)
    {
        g_passed++;
    }
    else
    {
        g_failed++;
        fprintf(stderr, "[FAIL] %s (line %d): %s\n", test_name, line, expr);
    }
}

#define CHECK(cond) check_impl((cond), #cond, __func__, __LINE__)

static void test_simple_command()
{
    pipeline_t p = {};
    char err[SHELL_MAX_ERRMSG] = {};

    auto status = pipeline_parse("ls -la /tmp\n", &p, err, sizeof(err));
    CHECK(status == SHELL_OK);
    CHECK(p.count == 1);
    CHECK(!p.background);
    CHECK(p.commands[0].argc == 3);
    CHECK(strcmp(p.commands[0].argv[0], "ls") == 0);
    CHECK(strcmp(p.commands[0].argv[1], "-la") == 0);
    CHECK(strcmp(p.commands[0].argv[2], "/tmp") == 0);
    CHECK(p.commands[0].argv[3] == nullptr);
    CHECK(p.commands[0].input_file == nullptr);
    CHECK(p.commands[0].output_file == nullptr);
    CHECK(p.commands[0].output_mode == REDIR_NONE);
    CHECK(p.raw_line != nullptr);
    CHECK(strcmp(p.raw_line, "ls -la /tmp") == 0);

    pipeline_free(&p);
}

static void test_quotes_and_escapes()
{
    pipeline_t p = {};
    char err[SHELL_MAX_ERRMSG] = {};

    const char* input =
        "echo \"hello world\" 'a | b > c & d' \"say \\\"hi\\\" \\\\ end\" "
        "foo\\ bar pre\"mid\"'post' \"\" ''";
    auto status = pipeline_parse(input, &p, err, sizeof(err));
    CHECK(status == SHELL_OK);
    CHECK(p.count == 1);
    CHECK(p.commands[0].argc == 8);
    CHECK(strcmp(p.commands[0].argv[0], "echo") == 0);
    CHECK(strcmp(p.commands[0].argv[1], "hello world") == 0);
    CHECK(strcmp(p.commands[0].argv[2], "a | b > c & d") == 0);
    CHECK(strcmp(p.commands[0].argv[3], "say \"hi\" \\ end") == 0);
    CHECK(strcmp(p.commands[0].argv[4], "foo bar") == 0);
    CHECK(strcmp(p.commands[0].argv[5], "premidpost") == 0);
    CHECK(strcmp(p.commands[0].argv[6], "") == 0);
    CHECK(strcmp(p.commands[0].argv[7], "") == 0);
    CHECK(p.commands[0].argv[8] == nullptr);

    pipeline_free(&p);
}

static void test_multistage_pipeline()
{
    pipeline_t p = {};
    char err[SHELL_MAX_ERRMSG] = {};

    const char* input = "cat /etc/passwd | grep root | cut -d: -f1 | sort";
    auto status = pipeline_parse(input, &p, err, sizeof(err));
    CHECK(status == SHELL_OK);
    CHECK(p.count == 4);
    CHECK(!p.background);

    CHECK(p.commands[0].argc == 2);
    CHECK(strcmp(p.commands[0].argv[0], "cat") == 0);
    CHECK(strcmp(p.commands[0].argv[1], "/etc/passwd") == 0);

    CHECK(p.commands[1].argc == 2);
    CHECK(strcmp(p.commands[1].argv[0], "grep") == 0);
    CHECK(strcmp(p.commands[1].argv[1], "root") == 0);

    CHECK(p.commands[2].argc == 3);
    CHECK(strcmp(p.commands[2].argv[0], "cut") == 0);
    CHECK(strcmp(p.commands[2].argv[1], "-d:") == 0);
    CHECK(strcmp(p.commands[2].argv[2], "-f1") == 0);

    CHECK(p.commands[3].argc == 1);
    CHECK(strcmp(p.commands[3].argv[0], "sort") == 0);

    pipeline_free(&p);
}

static void test_redirections()
{
    pipeline_t p = {};
    char err[SHELL_MAX_ERRMSG] = {};

    // Standard spaced redirections across pipeline stages
    auto status = pipeline_parse(
        "cat < input.txt | grep \"err\" | wc -l >> report.log", &p, err,
        sizeof(err));
    CHECK(status == SHELL_OK);
    CHECK(p.count == 3);
    CHECK(p.commands[0].input_file != nullptr);
    CHECK(strcmp(p.commands[0].input_file, "input.txt") == 0);
    CHECK(p.commands[0].output_file == nullptr);
    CHECK(p.commands[2].output_file != nullptr);
    CHECK(strcmp(p.commands[2].output_file, "report.log") == 0);
    CHECK(p.commands[2].output_mode == REDIR_APPEND);
    pipeline_free(&p);

    // Compact operators without whitespace and truncate mode
    status = pipeline_parse("sort<unsorted.txt>sorted.txt", &p, err,
                            sizeof(err));
    CHECK(status == SHELL_OK);
    CHECK(p.count == 1);
    CHECK(p.commands[0].argc == 1);
    CHECK(strcmp(p.commands[0].argv[0], "sort") == 0);
    CHECK(strcmp(p.commands[0].input_file, "unsorted.txt") == 0);
    CHECK(strcmp(p.commands[0].output_file, "sorted.txt") == 0);
    CHECK(p.commands[0].output_mode == REDIR_TRUNCATE);
    pipeline_free(&p);

    // Multiple output redirections: last one takes effect without leaking
    status = pipeline_parse("echo hi > first.txt >> second.txt", &p, err,
                            sizeof(err));
    CHECK(status == SHELL_OK);
    CHECK(strcmp(p.commands[0].output_file, "second.txt") == 0);
    CHECK(p.commands[0].output_mode == REDIR_APPEND);
    pipeline_free(&p);
}

static void test_background_flag()
{
    pipeline_t p = {};
    char err[SHELL_MAX_ERRMSG] = {};

    auto status = pipeline_parse("sleep 10 &", &p, err, sizeof(err));
    CHECK(status == SHELL_OK);
    CHECK(p.count == 1);
    CHECK(p.background);
    CHECK(strcmp(p.commands[0].argv[0], "sleep") == 0);
    CHECK(strcmp(p.commands[0].argv[1], "10") == 0);
    pipeline_free(&p);

    status = pipeline_parse("yes | head -n 5 > /tmp/out.txt&", &p, err,
                            sizeof(err));
    CHECK(status == SHELL_OK);
    CHECK(p.count == 2);
    CHECK(p.background);
    CHECK(strcmp(p.commands[1].output_file, "/tmp/out.txt") == 0);
    pipeline_free(&p);
}

static void test_empty_and_comments()
{
    pipeline_t p = {};
    char err[SHELL_MAX_ERRMSG] = {};

    CHECK(pipeline_parse("", &p, err, sizeof(err)) == SHELL_EMPTY);
    CHECK(pipeline_parse("   \t\r\n", &p, err, sizeof(err)) == SHELL_EMPTY);
    CHECK(pipeline_parse("   # pure comment line", &p, err, sizeof(err)) ==
        SHELL_EMPTY);

    auto status =
        pipeline_parse("echo foo#bar # trailing comment", &p, err, sizeof(err));
    CHECK(status == SHELL_OK);
    CHECK(p.count == 1);
    CHECK(p.commands[0].argc == 2);
    CHECK(strcmp(p.commands[0].argv[1], "foo#bar") == 0);
    pipeline_free(&p);
}

static void test_syntax_errors()
{
    static const char* const bad_inputs[] = {
        "| ls",
        "ls |",
        "ls | | wc -l",
        "ls >",
        "ls >>",
        "ls <",
        "ls < | wc",
        "ls > > out.txt",
        "echo \"unterminated double quote",
        "echo 'unterminated single quote",
        "echo trailing\\",
        "&",
        "sleep 1 & echo second",
        "> orphan_redirect.txt",
        "< orphan_input.txt",
    };

    for (size_t i = 0; i < sizeof(bad_inputs) / sizeof(bad_inputs[0]); ++i)
    {
        pipeline_t p = {};
        char err[SHELL_MAX_ERRMSG] = {};
        auto status = pipeline_parse(bad_inputs[i], &p, err, sizeof(err));
        CHECK(status == SHELL_ERR_SYNTAX);
        CHECK(p.count == 0);
        CHECK(p.commands == nullptr);
        CHECK(err[0] != '\0');
        pipeline_free(&p);
    }
}

static void test_limits()
{
    // Build a command line exceeding SHELL_MAX_COMMANDS
    char big_pipe[SHELL_MAX_COMMANDS * 8 + 64] = {};
    size_t pos = 0;
    for (size_t i = 0; i < SHELL_MAX_COMMANDS + 2; ++i)
    {
        int written = snprintf(big_pipe + pos, sizeof(big_pipe) - pos,
                               (i == 0) ? "true" : " | true");
        if (written > 0 && (size_t)written < sizeof(big_pipe) - pos)
        {
            pos += (size_t)written;
        }
    }

    pipeline_t p = {};
    char err[SHELL_MAX_ERRMSG] = {};
    auto status = pipeline_parse(big_pipe, &p, err, sizeof(err));
    CHECK(status == SHELL_ERR_LIMIT);
    CHECK(p.count == 0);
    pipeline_free(&p);

    // Build a command line exceeding SHELL_MAX_ARGS
    char big_args[SHELL_MAX_ARGS * 4 + 64] = {};
    pos = 0;
    for (size_t i = 0; i < SHELL_MAX_ARGS + 2; ++i)
    {
        int written = snprintf(big_args + pos, sizeof(big_args) - pos,
                               (i == 0) ? "echo" : " a");
        if (written > 0 && (size_t)written < sizeof(big_args) - pos)
        {
            pos += (size_t)written;
        }
    }

    status = pipeline_parse(big_args, &p, err, sizeof(err));
    CHECK(status == SHELL_ERR_LIMIT);
    CHECK(p.count == 0);
    pipeline_free(&p);
}

int main()
{
    test_simple_command();
    test_quotes_and_escapes();
    test_multistage_pipeline();
    test_redirections();
    test_background_flag();
    test_empty_and_comments();
    test_syntax_errors();
    test_limits();

    printf("test_myshell_parser: %d assertions passed, %d failed\n", g_passed,
           g_failed);
    return (g_failed == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}

#ifndef MYSHELL_SHELL_H
#define MYSHELL_SHELL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

static constexpr size_t SHELL_MAX_LINE = 4'096;
static constexpr size_t SHELL_MAX_ARGS = 128;
static constexpr size_t SHELL_MAX_COMMANDS = 32;
static constexpr size_t SHELL_MAX_JOBS = 64;
static constexpr size_t SHELL_MAX_PATH = 4'096;
static constexpr size_t SHELL_MAX_JOB_CMD = 256;
static constexpr size_t SHELL_MAX_ERRMSG = 256;

static constexpr int SHELL_EXIT_OK = 0;
static constexpr int SHELL_EXIT_GENERAL_ERR = 1;
static constexpr int SHELL_EXIT_SYNTAX_ERR = 2;
static constexpr int SHELL_EXIT_CANNOT_EXEC = 126;
static constexpr int SHELL_EXIT_NOT_FOUND = 127;
static constexpr int SHELL_EXIT_SIGNAL_BASE = 128;

static constexpr mode_t SHELL_FILE_MODE = 0644;

static_assert(SHELL_MAX_LINE >= 256);
static_assert(SHELL_MAX_ARGS >= 2);
static_assert(SHELL_MAX_COMMANDS >= 1);
static_assert(SHELL_MAX_JOBS >= 1);
static_assert(SHELL_MAX_JOB_CMD >= 32);

enum ShellStatus : uint8_t
{
    SHELL_OK = 0,
    SHELL_EMPTY,
    SHELL_ERR_SYNTAX,
    SHELL_ERR_NOMEM,
    SHELL_ERR_LIMIT,
    SHELL_ERR_IO,
    SHELL_ERR_EXEC,
    SHELL_ERR_JOB,
    SHELL_EXIT_REQUESTED,
};

#endif // MYSHELL_SHELL_H

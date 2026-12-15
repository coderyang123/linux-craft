#ifndef MYSHELL_PARSER_H
#define MYSHELL_PARSER_H

#include "shell.h"

#include <stddef.h>
#include <stdint.h>

enum RedirectMode : uint8_t
{
    REDIR_NONE = 0,
    REDIR_TRUNCATE, // >
    REDIR_APPEND, // >>
};

typedef struct
{
    char** argv; // nullptr-terminated argument vector
    size_t argc;
    size_t capacity;
    char* input_file; // Path for '<', or nullptr
    char* output_file; // Path for '>' or '>>', or nullptr
    enum RedirectMode output_mode;
} command_t;

typedef struct
{
    command_t* commands;
    size_t count;
    size_t capacity;
    bool background; // True when trailing '&' is present
    char* raw_line; // Trimmed copy of source line for job table display
} pipeline_t;

void pipeline_init(pipeline_t* pipeline);
void pipeline_free(pipeline_t* pipeline);

[[nodiscard]] enum ShellStatus pipeline_parse(const char* line,
                                              pipeline_t* out_pipeline,
                                              char* err_buf,
                                              size_t err_buf_size);

#endif // MYSHELL_PARSER_H

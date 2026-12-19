#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "parser.h"

#include <stdckdint.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static constexpr size_t STRBUF_INITIAL_CAP = 32;
static constexpr size_t ARGV_INITIAL_CAP = 8;
static constexpr size_t PIPELINE_INITIAL_CAP = 4;

enum TokenKind : uint8_t
{
    TOK_EOF = 0,
    TOK_WORD,
    TOK_PIPE, // |
    TOK_REDIR_IN, // <
    TOK_REDIR_OUT, // >
    TOK_REDIR_APP, // >>
    TOK_BG, // &
};

typedef struct
{
    char* data;
    size_t len;
    size_t cap;
} strbuf_t;

typedef struct
{
    const char* src;
    size_t pos;
} lexer_t;

static void set_error(char* err_buf, size_t err_buf_size, const char* msg)
{
    if (err_buf != nullptr && err_buf_size > 0)
    {
        (void)snprintf(err_buf, err_buf_size, "%s", msg);
    }
}

[[nodiscard]] static bool is_whitespace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] static bool is_operator_char(char c)
{
    return c == '|' || c == '<' || c == '>' || c == '&';
}

static void strbuf_free(strbuf_t* buf)
{
    free(buf->data);
    *buf = (strbuf_t){};
}

[[nodiscard]] static bool strbuf_push(strbuf_t* buf, char c)
{
    size_t needed = 0;
    if (ckd_add(&needed, buf->len, (size_t)2))
    {
        return false;
    }
    if (needed > buf->cap)
    {
        size_t new_cap = STRBUF_INITIAL_CAP;
        if (buf->cap != 0 && ckd_mul(&new_cap, buf->cap, (size_t)2))
        {
            return false;
        }
        if (new_cap < needed)
        {
            new_cap = needed;
        }
        auto grown = (char*)realloc(buf->data, new_cap);
        if (grown == nullptr)
        {
            return false;
        }
        buf->data = grown;
        buf->cap = new_cap;
    }
    buf->data[buf->len] = c;
    buf->len++;
    buf->data[buf->len] = '\0';
    return true;
}

[[nodiscard]] static char* strbuf_take(strbuf_t* buf)
{
    if (buf->data == nullptr)
    {
        auto empty = (char*)calloc(1, 1);
        return empty;
    }
    auto result = buf->data;
    *buf = (strbuf_t){};
    return result;
}

static void command_free(command_t* cmd)
{
    if (cmd == nullptr)
    {
        return;
    }
    if (cmd->argv != nullptr)
    {
        for (size_t i = 0; i < cmd->argc; ++i)
        {
            free(cmd->argv[i]);
        }
        free((void*)cmd->argv);
    }
    free(cmd->input_file);
    free(cmd->output_file);
    *cmd = (command_t)
    {
    };
}

[[nodiscard]] static enum ShellStatus command_push_arg(command_t* cmd,
                                                       char* word,
                                                       char* err_buf,
                                                       size_t err_buf_size)
{
    if (cmd->argc >= SHELL_MAX_ARGS - 1)
    {
        free(word);
        set_error(err_buf, err_buf_size, "too many arguments in command");
        return SHELL_ERR_LIMIT;
    }
    size_t needed = 0;
    if (ckd_add(&needed, cmd->argc, (size_t)2))
    {
        free(word);
        set_error(err_buf, err_buf_size, "too many arguments in command");
        return SHELL_ERR_LIMIT;
    }
    if (needed > cmd->capacity)
    {
        size_t new_cap = ARGV_INITIAL_CAP;
        if (cmd->capacity != 0 && ckd_mul(&new_cap, cmd->capacity, (size_t)2))
        {
            new_cap = SHELL_MAX_ARGS;
        }
        if (new_cap > SHELL_MAX_ARGS)
        {
            new_cap = SHELL_MAX_ARGS;
        }
        if (new_cap < needed)
        {
            new_cap = needed;
        }
        size_t alloc_bytes = 0;
        if (ckd_mul(&alloc_bytes, new_cap, sizeof(char*)))
        {
            free(word);
            set_error(err_buf, err_buf_size, "out of memory");
            return SHELL_ERR_NOMEM;
        }
        auto grown = (char**)realloc((void*)cmd->argv, alloc_bytes);
        if (grown == nullptr)
        {
            free(word);
            set_error(err_buf, err_buf_size, "out of memory");
            return SHELL_ERR_NOMEM;
        }
        cmd->argv = grown;
        cmd->capacity = new_cap;
    }
    cmd->argv[cmd->argc] = word;
    cmd->argc++;
    cmd->argv[cmd->argc] = nullptr;
    return SHELL_OK;
}

[[nodiscard]] static enum ShellStatus pipeline_push_cmd(pipeline_t* pipeline,
                                                        command_t* cmd,
                                                        char* err_buf,
                                                        size_t err_buf_size)
{
    if (pipeline->count >= SHELL_MAX_COMMANDS)
    {
        command_free(cmd);
        set_error(err_buf, err_buf_size, "too many commands in pipeline");
        return SHELL_ERR_LIMIT;
    }
    size_t needed = 0;
    if (ckd_add(&needed, pipeline->count, (size_t)1))
    {
        command_free(cmd);
        set_error(err_buf, err_buf_size, "too many commands in pipeline");
        return SHELL_ERR_LIMIT;
    }
    if (needed > pipeline->capacity)
    {
        size_t new_cap = PIPELINE_INITIAL_CAP;
        if (pipeline->capacity != 0 &&
            ckd_mul(&new_cap, pipeline->capacity, (size_t)2))
        {
            new_cap = SHELL_MAX_COMMANDS;
        }
        if (new_cap > SHELL_MAX_COMMANDS)
        {
            new_cap = SHELL_MAX_COMMANDS;
        }
        if (new_cap < needed)
        {
            new_cap = needed;
        }
        size_t alloc_bytes = 0;
        if (ckd_mul(&alloc_bytes, new_cap, sizeof(command_t)))
        {
            command_free(cmd);
            set_error(err_buf, err_buf_size, "out of memory");
            return SHELL_ERR_NOMEM;
        }
        auto grown = (command_t*)realloc(pipeline->commands, alloc_bytes);
        if (grown == nullptr)
        {
            command_free(cmd);
            set_error(err_buf, err_buf_size, "out of memory");
            return SHELL_ERR_NOMEM;
        }
        pipeline->commands = grown;
        pipeline->capacity = new_cap;
    }
    pipeline->commands[pipeline->count] = *cmd;
    pipeline->count++;
    *cmd = (command_t)
    {
    };
    return SHELL_OK;
}

[[nodiscard]] static char* dup_trimmed_line(const char* line)
{
    size_t start = 0;
    while (line[start] != '\0' && is_whitespace(line[start]))
    {
        start++;
    }
    size_t end = strlen(line);
    while (end > start && is_whitespace(line[end - 1]))
    {
        end--;
    }
    size_t len = end - start;
    size_t alloc_bytes = 0;
    if (ckd_add(&alloc_bytes, len, (size_t)1))
    {
        return nullptr;
    }
    auto copy = (char*)malloc(alloc_bytes);
    if (copy == nullptr)
    {
        return nullptr;
    }
    if (len > 0)
    {
        memcpy(copy, line + start, len);
    }
    copy[len] = '\0';
    return copy;
}

[[nodiscard]] static enum ShellStatus next_token(lexer_t* lex,
                                                 enum TokenKind* out_kind,
                                                 char** out_word,
                                                 char* err_buf,
                                                 size_t err_buf_size)
{
    *out_kind = TOK_EOF;
    *out_word = nullptr;

    // Skip whitespace
    while (lex->src[lex->pos] != '\0' && is_whitespace(lex->src[lex->pos]))
    {
        lex->pos++;
    }

    char c = lex->src[lex->pos];
    if (c == '\0' || c == '#')
    {
        // End of line or shell comment starting at word boundary
        *out_kind = TOK_EOF;
        return SHELL_OK;
    }

    // Operators
    if (c == '|')
    {
        lex->pos++;
        *out_kind = TOK_PIPE;
        return SHELL_OK;
    }
    if (c == '<')
    {
        lex->pos++;
        *out_kind = TOK_REDIR_IN;
        return SHELL_OK;
    }
    if (c == '>')
    {
        lex->pos++;
        if (lex->src[lex->pos] == '>')
        {
            lex->pos++;
            *out_kind = TOK_REDIR_APP;
        }
        else
        {
            *out_kind = TOK_REDIR_OUT;
        }
        return SHELL_OK;
    }
    if (c == '&')
    {
        lex->pos++;
        *out_kind = TOK_BG;
        return SHELL_OK;
    }

    // Word token (supports single quotes, double quotes, and backslash escapes)
    strbuf_t buf = {};
    while (lex->src[lex->pos] != '\0')
    {
        char ch = lex->src[lex->pos];
        if (is_whitespace(ch) || is_operator_char(ch))
        {
            break;
        }

        if (ch == '\'')
        {
            lex->pos++;
            while (lex->src[lex->pos] != '\0' && lex->src[lex->pos] != '\'')
            {
                if (!strbuf_push(&buf, lex->src[lex->pos]))
                {
                    strbuf_free(&buf);
                    set_error(err_buf, err_buf_size, "out of memory");
                    return SHELL_ERR_NOMEM;
                }
                lex->pos++;
            }
            if (lex->src[lex->pos] != '\'')
            {
                strbuf_free(&buf);
                set_error(err_buf, err_buf_size, "unterminated single quote");
                return SHELL_ERR_SYNTAX;
            }
            lex->pos++; // consume closing '\''
            continue;
        }

        if (ch == '"')
        {
            lex->pos++;
            while (lex->src[lex->pos] != '\0' && lex->src[lex->pos] != '"')
            {
                char qch = lex->src[lex->pos];
                if (qch == '\\')
                {
                    char next = lex->src[lex->pos + 1];
                    if (next == '\0')
                    {
                        strbuf_free(&buf);
                        set_error(err_buf, err_buf_size,
                                  "unterminated double quote");
                        return SHELL_ERR_SYNTAX;
                    }
                    if (next == '"' || next == '\\' || next == '$' ||
                        next == '`')
                    {
                        if (!strbuf_push(&buf, next))
                        {
                            strbuf_free(&buf);
                            set_error(err_buf, err_buf_size, "out of memory");
                            return SHELL_ERR_NOMEM;
                        }
                        lex->pos += 2;
                        continue;
                    }
                    // Preserve literal backslash for non-special characters
                    if (!strbuf_push(&buf, qch))
                    {
                        strbuf_free(&buf);
                        set_error(err_buf, err_buf_size, "out of memory");
                        return SHELL_ERR_NOMEM;
                    }
                    lex->pos++;
                    continue;
                }
                if (!strbuf_push(&buf, qch))
                {
                    strbuf_free(&buf);
                    set_error(err_buf, err_buf_size, "out of memory");
                    return SHELL_ERR_NOMEM;
                }
                lex->pos++;
            }
            if (lex->src[lex->pos] != '"')
            {
                strbuf_free(&buf);
                set_error(err_buf, err_buf_size, "unterminated double quote");
                return SHELL_ERR_SYNTAX;
            }
            lex->pos++; // consume closing '"'
            continue;
        }

        if (ch == '\\')
        {
            char next = lex->src[lex->pos + 1];
            if (next == '\0')
            {
                strbuf_free(&buf);
                set_error(err_buf, err_buf_size, "trailing backslash escape");
                return SHELL_ERR_SYNTAX;
            }
            if (!strbuf_push(&buf, next))
            {
                strbuf_free(&buf);
                set_error(err_buf, err_buf_size, "out of memory");
                return SHELL_ERR_NOMEM;
            }
            lex->pos += 2;
            continue;
        }

        if (!strbuf_push(&buf, ch))
        {
            strbuf_free(&buf);
            set_error(err_buf, err_buf_size, "out of memory");
            return SHELL_ERR_NOMEM;
        }
        lex->pos++;
    }

    auto word = strbuf_take(&buf);
    if (word == nullptr)
    {
        set_error(err_buf, err_buf_size, "out of memory");
        return SHELL_ERR_NOMEM;
    }

    *out_kind = TOK_WORD;
    *out_word = word;
    return SHELL_OK;
}

void pipeline_init(pipeline_t* pipeline)
{
    if (pipeline == nullptr)
    {
        return;
    }
    *pipeline = (pipeline_t)
    {
    };
}

void pipeline_free(pipeline_t* pipeline)
{
    if (pipeline == nullptr)
    {
        return;
    }
    if (pipeline->commands != nullptr)
    {
        for (size_t i = 0; i < pipeline->count; ++i)
        {
            command_free(&pipeline->commands[i]);
        }
        free(pipeline->commands);
    }
    free(pipeline->raw_line);
    *pipeline = (pipeline_t)
    {
    };
}

[[nodiscard]] enum ShellStatus pipeline_parse(const char* line,
                                              pipeline_t* out_pipeline,
                                              char* err_buf,
                                              size_t err_buf_size)
{
    if (err_buf != nullptr && err_buf_size > 0)
    {
        err_buf[0] = '\0';
    }
    if (line == nullptr || out_pipeline == nullptr)
    {
        set_error(err_buf, err_buf_size, "invalid parser arguments");
        return SHELL_ERR_SYNTAX;
    }

    pipeline_init(out_pipeline);
    if (strnlen(line, SHELL_MAX_LINE) >= SHELL_MAX_LINE)
    {
        set_error(err_buf, err_buf_size, "input line exceeds maximum length");
        return SHELL_ERR_LIMIT;
    }
    lexer_t lex = {.src = line, .pos = 0};
    command_t current = {};
    bool expecting_command = false;

    for (;;)
    {
        enum TokenKind kind = TOK_EOF;
        char* word = nullptr;
        auto status = next_token(&lex, &kind, &word, err_buf, err_buf_size);
        if (status != SHELL_OK)
        {
            command_free(&current);
            pipeline_free(out_pipeline);
            return status;
        }

        switch (kind)
        {
        case TOK_WORD:
            {
                status = command_push_arg(&current, word, err_buf, err_buf_size);
                if (status != SHELL_OK)
                {
                    command_free(&current);
                    pipeline_free(out_pipeline);
                    return status;
                }
                expecting_command = false;
                break;
            }

        case TOK_REDIR_IN:
        case TOK_REDIR_OUT:
        case TOK_REDIR_APP:
            {
                enum TokenKind target_kind = TOK_EOF;
                char* target_word = nullptr;
                status = next_token(&lex, &target_kind, &target_word, err_buf,
                                    err_buf_size);
                if (status != SHELL_OK)
                {
                    command_free(&current);
                    pipeline_free(out_pipeline);
                    return status;
                }
                if (target_kind != TOK_WORD || target_word == nullptr)
                {
                    free(target_word);
                    command_free(&current);
                    pipeline_free(out_pipeline);
                    set_error(err_buf, err_buf_size,
                              "expected filename after redirection operator");
                    return SHELL_ERR_SYNTAX;
                }
                if (kind == TOK_REDIR_IN)
                {
                    free(current.input_file);
                    current.input_file = target_word;
                }
                else
                {
                    free(current.output_file);
                    current.output_file = target_word;
                    current.output_mode = (kind == TOK_REDIR_APP)
                                              ? REDIR_APPEND
                                              : REDIR_TRUNCATE;
                }
                break;
            }

        case TOK_PIPE:
            {
                if (current.argc == 0)
                {
                    command_free(&current);
                    pipeline_free(out_pipeline);
                    set_error(err_buf, err_buf_size, "empty command before '|'");
                    return SHELL_ERR_SYNTAX;
                }
                status =
                    pipeline_push_cmd(out_pipeline, &current, err_buf, err_buf_size);
                if (status != SHELL_OK)
                {
                    pipeline_free(out_pipeline);
                    return status;
                }
                expecting_command = true;
                break;
            }

        case TOK_BG:
            {
                if (current.argc == 0)
                {
                    command_free(&current);
                    pipeline_free(out_pipeline);
                    set_error(err_buf, err_buf_size,
                              "unexpected '&' without preceding command");
                    return SHELL_ERR_SYNTAX;
                }
                status =
                    pipeline_push_cmd(out_pipeline, &current, err_buf, err_buf_size);
                if (status != SHELL_OK)
                {
                    pipeline_free(out_pipeline);
                    return status;
                }
                out_pipeline->background = true;

                enum TokenKind trailing_kind = TOK_EOF;
                char* trailing_word = nullptr;
                status = next_token(&lex, &trailing_kind, &trailing_word, err_buf,
                                    err_buf_size);
                free(trailing_word);
                if (status != SHELL_OK)
                {
                    pipeline_free(out_pipeline);
                    return status;
                }
                if (trailing_kind != TOK_EOF)
                {
                    pipeline_free(out_pipeline);
                    set_error(err_buf, err_buf_size, "unexpected token after '&'");
                    return SHELL_ERR_SYNTAX;
                }
                goto done;
            }

        case TOK_EOF:
            {
                if (expecting_command)
                {
                    command_free(&current);
                    pipeline_free(out_pipeline);
                    set_error(err_buf, err_buf_size, "expected command after '|'");
                    return SHELL_ERR_SYNTAX;
                }
                if (current.argc == 0)
                {
                    if (current.input_file != nullptr ||
                        current.output_file != nullptr)
                    {
                        command_free(&current);
                        pipeline_free(out_pipeline);
                        set_error(err_buf, err_buf_size,
                                  "missing command for redirection");
                        return SHELL_ERR_SYNTAX;
                    }
                    if (out_pipeline->count == 0)
                    {
                        command_free(&current);
                        pipeline_free(out_pipeline);
                        return SHELL_EMPTY;
                    }
                }
                else
                {
                    status = pipeline_push_cmd(out_pipeline, &current, err_buf,
                                               err_buf_size);
                    if (status != SHELL_OK)
                    {
                        pipeline_free(out_pipeline);
                        return status;
                    }
                }
                goto done;
            }
        }
    }

done:
    out_pipeline->raw_line = dup_trimmed_line(line);
    if (out_pipeline->raw_line == nullptr)
    {
        pipeline_free(out_pipeline);
        set_error(err_buf, err_buf_size, "out of memory");
        return SHELL_ERR_NOMEM;
    }
    return SHELL_OK;
}
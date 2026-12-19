#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static constexpr size_t MAX_CAPTURE = 16'384;
static constexpr int POLL_TIMEOUT_MS = 5'000;

static const char* g_shell_path = nullptr;
static char g_tmpdir[PATH_MAX] = {};
static int g_passed = 0;

static void cleanup_tmpdir()
{
    if (g_tmpdir[0] == '\0')
    {
        return;
    }
    static const char* const files[] = {
        "redir.txt",
        "pwd.txt",
        "noexec",
        "bg.txt",
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
    {
        char path[PATH_MAX] = {};
        int n = snprintf(path, sizeof(path), "%s/%s", g_tmpdir, files[i]);
        if (n > 0 && (size_t)n < sizeof(path))
        {
            (void)unlink(path);
        }
    }
    (void)rmdir(g_tmpdir);
    g_tmpdir[0] = '\0';
}

static void check_impl(bool cond, const char* expr, const char* fn, int line)
{
    if (!cond)
    {
        fprintf(stderr, "[FAIL] %s (line %d): %s\n", fn, line, expr);
        abort();
    }
    g_passed++;
}

#define CHECK(cond) check_impl((cond), #cond, __func__, __LINE__)

typedef struct
{
    int exit_code;
    char out[MAX_CAPTURE];
    size_t out_len;
    char err[MAX_CAPTURE];
    size_t err_len;
} run_result_t;

static void set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    CHECK(flags >= 0);
    CHECK(fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
}

static run_result_t run_shell(const char* input, size_t input_len)
{
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    CHECK(pipe2(in_pipe, O_CLOEXEC) == 0);
    CHECK(pipe2(out_pipe, O_CLOEXEC) == 0);
    CHECK(pipe2(err_pipe, O_CLOEXEC) == 0);

    pid_t pid = fork();
    CHECK(pid >= 0);

    if (pid == 0)
    {
        (void)dup2(in_pipe[0], STDIN_FILENO);
        (void)dup2(out_pipe[1], STDOUT_FILENO);
        (void)dup2(err_pipe[1], STDERR_FILENO);
        (void)close(in_pipe[0]);
        (void)close(in_pipe[1]);
        (void)close(out_pipe[0]);
        (void)close(out_pipe[1]);
        (void)close(err_pipe[0]);
        (void)close(err_pipe[1]);

        char* const argv[] = {(char*)g_shell_path, nullptr};
        execv(g_shell_path, argv);
        _exit(127);
    }

    (void)close(in_pipe[0]);
    (void)close(out_pipe[1]);
    (void)close(err_pipe[1]);

    set_nonblock(in_pipe[1]);
    set_nonblock(out_pipe[0]);
    set_nonblock(err_pipe[0]);

    run_result_t res = {};
    size_t in_pos = 0;
    int in_fd = in_pipe[1];
    int out_fd = out_pipe[0];
    int err_fd = err_pipe[0];

    if (input_len == 0)
    {
        (void)close(in_fd);
        in_fd = -1;
    }

    while (in_fd >= 0 || out_fd >= 0 || err_fd >= 0)
    {
        struct pollfd fds[3] = {
            {.fd = in_fd, .events = POLLOUT, .revents = 0},
            {.fd = out_fd, .events = POLLIN, .revents = 0},
            {.fd = err_fd, .events = POLLIN, .revents = 0},
        };
        int ready = poll(fds, 3, POLL_TIMEOUT_MS);
        if (ready < 0 && errno == EINTR)
        {
            continue;
        }
        CHECK(ready > 0);

        if (in_fd >= 0 && (fds[0].revents & (POLLOUT | POLLERR | POLLHUP)) != 0)
        {
            ssize_t nw = write(in_fd, input + in_pos, input_len - in_pos);
            if (nw > 0)
            {
                in_pos += (size_t)nw;
                if (in_pos >= input_len)
                {
                    (void)close(in_fd);
                    in_fd = -1;
                }
            }
            else if (nw < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                errno != EINTR)
            {
                (void)close(in_fd);
                in_fd = -1;
            }
        }

        if (out_fd >= 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
        {
            char scratch[1024] = {};
            ssize_t nr = read(out_fd, scratch, sizeof(scratch));
            if (nr > 0)
            {
                size_t room = (MAX_CAPTURE - 1) - res.out_len;
                size_t copy = ((size_t)nr < room) ? (size_t)nr : room;
                if (copy > 0)
                {
                    memcpy(res.out + res.out_len, scratch, copy);
                    res.out_len += copy;
                    res.out[res.out_len] = '\0';
                }
            }
            else if (nr == 0 || (nr < 0 && errno != EAGAIN &&
                errno != EWOULDBLOCK && errno != EINTR))
            {
                (void)close(out_fd);
                out_fd = -1;
            }
        }

        if (err_fd >= 0 && (fds[2].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
        {
            char scratch[1024] = {};
            ssize_t nr = read(err_fd, scratch, sizeof(scratch));
            if (nr > 0)
            {
                size_t room = (MAX_CAPTURE - 1) - res.err_len;
                size_t copy = ((size_t)nr < room) ? (size_t)nr : room;
                if (copy > 0)
                {
                    memcpy(res.err + res.err_len, scratch, copy);
                    res.err_len += copy;
                    res.err[res.err_len] = '\0';
                }
            }
            else if (nr == 0 || (nr < 0 && errno != EAGAIN &&
                errno != EWOULDBLOCK && errno != EINTR))
            {
                (void)close(err_fd);
                err_fd = -1;
            }
        }
    }

    int status = 0;
    pid_t wp = 0;
    do
    {
        wp = waitpid(pid, &status, 0);
    }
    while (wp < 0 && errno == EINTR);
    CHECK(wp == pid);
    CHECK(WIFEXITED(status));
    res.exit_code = WEXITSTATUS(status);
    return res;
}

static run_result_t run_shell_str(const char* script)
{
    return run_shell(script, strlen(script));
}

static void read_file_exact(const char* path, char* buf, size_t buf_size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    size_t total = 0;
    while (total + 1 < buf_size)
    {
        ssize_t n = read(fd, buf + total, buf_size - 1 - total);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        CHECK(n >= 0);
        if (n == 0)
        {
            break;
        }
        total += (size_t)n;
    }
    buf[total] = '\0';
    (void)close(fd);
}

static void test_single_command()
{
    auto res = run_shell_str("echo hello world\n");
    CHECK(res.exit_code == 0);
    CHECK(strcmp(res.out, "hello world\n") == 0);
    CHECK(res.err_len == 0);
}

static void test_multistage_pipeline()
{
    auto res = run_shell_str("printf 'abc\\n' | tr a-z A-Z | wc -c\n");
    CHECK(res.exit_code == 0);
    const char* p = res.out;
    while (*p == ' ' || *p == '\t')
    {
        p++;
    }
    CHECK(strcmp(p, "4\n") == 0);
}

static void test_redirections()
{
    char redir_path[PATH_MAX] = {};
    int n = snprintf(redir_path, sizeof(redir_path), "%s/redir.txt", g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(redir_path));

    char script[PATH_MAX * 3 + 128] = {};
    n = snprintf(script, sizeof(script),
                 "echo first > %s\n"
                 "echo second >> %s\n"
                 "cat < %s\n",
                 redir_path, redir_path, redir_path);
    CHECK(n > 0 && (size_t)n < sizeof(script));

    auto res = run_shell_str(script);
    CHECK(res.exit_code == 0);
    CHECK(strcmp(res.out, "first\nsecond\n") == 0);
}

static void test_builtins_and_fd_restore()
{
    char pwd_file[PATH_MAX] = {};
    int n = snprintf(pwd_file, sizeof(pwd_file), "%s/pwd.txt", g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(pwd_file));

    char script[PATH_MAX * 3 + 256] = {};
    n = snprintf(script, sizeof(script),
                 "cd %s\n"
                 "pwd > %s\n"
                 "pwd\n"
                 "export CRAFT_TEST_VAR=hello_c23\n"
                 "printenv CRAFT_TEST_VAR\n"
                 "unset CRAFT_TEST_VAR\n"
                 "pwd < %s/does_not_exist_12345\n"
                 "echo restored_ok\n",
                 g_tmpdir, pwd_file, g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(script));

    auto res = run_shell_str(script);
    CHECK(res.exit_code == 0);

    char expected_out[PATH_MAX + 128] = {};
    n = snprintf(expected_out, sizeof(expected_out),
                 "%s\nhello_c23\nrestored_ok\n", g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(expected_out));
    CHECK(strcmp(res.out, expected_out) == 0);

    char saved_pwd[PATH_MAX] = {};
    read_file_exact(pwd_file, saved_pwd, sizeof(saved_pwd));
    char expected_pwd[PATH_MAX + 8] = {};
    n = snprintf(expected_pwd, sizeof(expected_pwd), "%s\n", g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(expected_pwd));
    CHECK(strcmp(saved_pwd, expected_pwd) == 0);

    // Confirm unset removed the variable
    auto unset_res = run_shell_str(
        "export CRAFT_TMP_UNSET=val\n"
        "unset CRAFT_TMP_UNSET\n"
        "printenv CRAFT_TMP_UNSET\n");
    CHECK(unset_res.exit_code != 0);
    CHECK(unset_res.out_len == 0);
}

static void test_exit_codes()
{
    auto r127 = run_shell_str("definitely_no_such_command_xyz_9876\n");
    CHECK(r127.exit_code == 127);

    char noexec_path[PATH_MAX] = {};
    int n = snprintf(noexec_path, sizeof(noexec_path), "%s/noexec", g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(noexec_path));
    int fd = open(noexec_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    CHECK(fd >= 0);
    CHECK(close(fd) == 0);

    char script[PATH_MAX + 32] = {};
    n = snprintf(script, sizeof(script), "%s\n", noexec_path);
    CHECK(n > 0 && (size_t)n < sizeof(script));
    auto r126 = run_shell_str(script);
    CHECK(r126.exit_code == 126);

    auto rsig = run_shell_str("sh -c 'kill -TERM $$'\n");
    CHECK(rsig.exit_code == 128 + SIGTERM);

    auto rexit_ok = run_shell_str("exit 42\n");
    CHECK(rexit_ok.exit_code == 42);

    auto rexit_plus = run_shell_str("exit +42\n");
    CHECK(rexit_plus.exit_code == 2);

    auto rexit_ws = run_shell_str("exit \" 42\"\n");
    CHECK(rexit_ws.exit_code == 2);
}

static void test_sigpipe()
{
    auto res = run_shell_str("yes | head -n 1\n");
    CHECK(res.exit_code == 0);
    CHECK(strcmp(res.out, "y\n") == 0);
}

static void test_background_reaping()
{
    char bg_path[PATH_MAX] = {};
    int n = snprintf(bg_path, sizeof(bg_path), "%s/bg.txt", g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(bg_path));

    char script[PATH_MAX + 128] = {};
    n = snprintf(script, sizeof(script),
                 "sleep 0.1 &\n"
                 "jobs\n"
                 "echo bg_marker > %s &\n"
                 "sleep 0.35\n"
                 "jobs\n",
                 bg_path);
    CHECK(n > 0 && (size_t)n < sizeof(script));

    auto res = run_shell_str(script);
    CHECK(res.exit_code == 0);
    CHECK(strstr(res.out, "[1] Running") != nullptr);
    // After sleeping past completion, jobs should no longer list job 1 as Running.
    const char* second_jobs = strstr(res.out, "[1] Running");
    CHECK(second_jobs != nullptr);
    CHECK(strstr(second_jobs + 1, "[1] Running") == nullptr);

    char bg_buf[64] = {};
    read_file_exact(bg_path, bg_buf, sizeof(bg_buf));
    CHECK(strcmp(bg_buf, "bg_marker\n") == 0);
}

static void test_embedded_nul()
{
    static constexpr char input[] = "echo ok\0ignored\n";
    auto res = run_shell(input, sizeof(input) - 1);
    CHECK(res.exit_code == 2);
    CHECK(strstr(res.err, "NUL") != nullptr);
}

int main(int argc, char** argv)
{
    if (argc != 2 || argv[1] == nullptr || argv[1][0] == '\0')
    {
        fprintf(stderr, "usage: %s <path-to-myshell>\n",
                (argc > 0 && argv[0] != nullptr)
                    ? argv[0]
                    : "test_shell_integration");
        return EXIT_FAILURE;
    }

    (void)signal(SIGPIPE, SIG_IGN);
    g_shell_path = argv[1];

    char tmpl[] = "/tmp/myshell_test_XXXXXX";
    char* created = mkdtemp(tmpl);
    CHECK(created != nullptr);
    CHECK(strlen(created) < sizeof(g_tmpdir));
    memcpy(g_tmpdir, created, strlen(created) + 1);
    (void)atexit(cleanup_tmpdir);

    test_single_command();
    test_multistage_pipeline();
    test_redirections();
    test_builtins_and_fd_restore();
    test_exit_codes();
    test_sigpipe();
    test_background_reaping();
    test_embedded_nul();

    cleanup_tmpdir();
    printf("test_shell_integration: %d assertions passed\n", g_passed);
    return EXIT_SUCCESS;
}
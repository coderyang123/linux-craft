#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kv_common.h"
#include "kv_resp.h"
#include "kv_server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_failures = 0;

static void check_true(bool cond, const char* msg, int line)
{
    if (!cond)
    {
        fprintf(stderr, "  [FAIL] line %d: %s\n", line, msg);
        g_failures++;
    }
}

static void sleep_ms(int64_t ms)
{
    struct timespec ts = {
        .tv_sec = (time_t)(ms / 1'000),
        .tv_nsec = (long)((ms % 1'000) * 1'000'000),
    };
    (void)nanosleep(&ts, nullptr);
}

[[nodiscard]] static bool write_all(int fd, const char* data, size_t len)
{
    size_t sent = 0U;
    while (sent < len)
    {
        auto n = write(fd, data + sent, len - sent);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

[[nodiscard]] static int tcp_connect_loopback(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        return -1;
    }
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

[[nodiscard]] static bool read_until_eof(int fd, kv_buf_t* out)
{
    char tmp[1'024] = {};
    for (;;)
    {
        auto n = read(fd, tmp, sizeof(tmp));
        if (n > 0)
        {
            if (kv_buf_append(out, tmp, (size_t)n) != KV_OK)
            {
                return false;
            }
            continue;
        }
        if (n == 0)
        {
            return true;
        }
        if (errno == EINTR)
        {
            continue;
        }
        return false;
    }
}

[[nodiscard]] static bool read_one_raw_frame(int fd, kv_buf_t* rx, kv_buf_t* raw_out)
{
    kv_buf_clear(raw_out);
    kv_buf_t pretty = {};
    char tmp[4'096] = {};
    for (;;)
    {
        if (kv_buf_len(rx) > 0U)
        {
            size_t consumed = 0U;
            auto st = kv_resp_format_reply(kv_buf_data(rx), kv_buf_len(rx), &pretty, &consumed);
            if (st == KV_RESP_OK)
            {
                bool ok = kv_buf_append(raw_out, kv_buf_data(rx), consumed) == KV_OK;
                kv_buf_consume(rx, consumed);
                kv_buf_free(&pretty);
                return ok;
            }
            if (st == KV_RESP_ERROR)
            {
                kv_buf_free(&pretty);
                return false;
            }
        }
        auto n = read(fd, tmp, sizeof(tmp));
        if (n <= 0)
        {
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            kv_buf_free(&pretty);
            return false;
        }
        if (kv_buf_append(rx, tmp, (size_t)n) != KV_OK)
        {
            kv_buf_free(&pretty);
            return false;
        }
    }
}

[[nodiscard]] static bool send_cmd_get_raw(
    uint16_t port,
    const kv_slice_t* argv,
    size_t argc,
    kv_buf_t* raw_out
)
{
    int fd = tcp_connect_loopback(port);
    if (fd < 0)
    {
        return false;
    }
    kv_buf_t tx = {};
    kv_buf_t rx = {};
    bool ok = (kv_resp_encode_argv(&tx, argv, argc) == KV_OK)
        && write_all(fd, kv_buf_data(&tx), kv_buf_len(&tx))
        && read_one_raw_frame(fd, &rx, raw_out);
    kv_buf_free(&tx);
    kv_buf_free(&rx);
    close(fd);
    return ok;
}

typedef struct srv_proc
{
    pid_t pid;
    uint16_t port;
} srv_proc_t;

[[nodiscard]] static srv_proc_t spawn_server()
{
    srv_proc_t proc = {.pid = -1, .port = 0U};
    int pfd[2] = {-1, -1};
    if (pipe(pfd) < 0)
    {
        return proc;
    }
    fflush(stdout);
    fflush(stderr);
    auto pid = fork();
    if (pid < 0)
    {
        close(pfd[0]);
        close(pfd[1]);
        return proc;
    }
    if (pid == 0)
    {
        close(pfd[0]);
        kv_server_config_t cfg = {
            .bind_addr = "127.0.0.1",
            .port = 0U,
            .wal_path = nullptr,
            .fsync_policy = KV_FSYNC_NO,
            .replicaof_host = nullptr,
            .replicaof_port = 0U,
        };
        kv_server_t srv = {};
        if (kv_server_init(&srv, &cfg) != KV_OK)
        {
            close(pfd[1]);
            exit(EXIT_FAILURE);
        }
        uint16_t bound = srv.port;
        if (write(pfd[1], &bound, sizeof(bound)) != (ssize_t)sizeof(bound))
        {
            close(pfd[1]);
            kv_server_destroy(&srv);
            exit(EXIT_FAILURE);
        }
        close(pfd[1]);
        auto rc = kv_server_run(&srv);
        kv_server_destroy(&srv);
        exit(rc == KV_OK ? EXIT_SUCCESS : EXIT_FAILURE);
    }

    close(pfd[1]);
    uint16_t bound = 0U;
    ssize_t got = read(pfd[0], &bound, sizeof(bound));
    close(pfd[0]);
    if (got != (ssize_t)sizeof(bound) || bound == 0U)
    {
        (void)kill(pid, SIGTERM);
        (void)waitpid(pid, nullptr, 0);
        return proc;
    }
    proc.pid = pid;
    proc.port = bound;
    return proc;
}

static void stop_server(srv_proc_t* proc)
{
    if (proc == nullptr || proc->pid <= 0)
    {
        return;
    }
    (void)kill(proc->pid, SIGTERM);
    int wstatus = 0;
    check_true(waitpid(proc->pid, &wstatus, 0) == proc->pid, "waitpid server child", __LINE__);
    check_true(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0, "server exited cleanly", __LINE__);
    proc->pid = -1;
    proc->port = 0U;
}

[[nodiscard]] static int run_cli_capture(char* const argv[], kv_buf_t* out_stdout)
{
    int pfd[2] = {-1, -1};
    if (pipe(pfd) < 0)
    {
        return -1;
    }
    fflush(stdout);
    fflush(stderr);
    auto pid = fork();
    if (pid < 0)
    {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0)
    {
        close(pfd[0]);
        (void)dup2(pfd[1], STDOUT_FILENO);
        (void)dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    if (out_stdout != nullptr)
    {
        kv_buf_clear(out_stdout);
        (void)read_until_eof(pfd[0], out_stdout);
    }
    close(pfd[0]);
    int wstatus = 0;
    if (waitpid(pid, &wstatus, 0) != pid)
    {
        return -1;
    }
    return WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1;
}

static void test_half_close_pipeline_and_sanitization(uint16_t master_port)
{
    printf("[ITEST] Half-close drain, 50-command pipeline, CRLF injection & self-replicaof...\n");

    // 1. Half-close (send PING + shutdown SHUT_WR) still receives +PONG\r\n
    int fd = tcp_connect_loopback(master_port);
    check_true(fd >= 0, "connect master for half-close", __LINE__);
    if (fd >= 0)
    {
        check_true(write_all(fd, "PING\r\n", 6U), "send PING", __LINE__);
        check_true(shutdown(fd, SHUT_WR) == 0, "shutdown SHUT_WR", __LINE__);
        kv_buf_t resp = {};
        check_true(read_until_eof(fd, &resp), "read half-close reply", __LINE__);
        check_true(strcmp(kv_buf_data(&resp), "+PONG\r\n") == 0, "half-close returned +PONG", __LINE__);
        kv_buf_free(&resp);
        close(fd);
    }

    // 2. Pipelining 50 commands in a single write()
    fd = tcp_connect_loopback(master_port);
    check_true(fd >= 0, "connect master for pipeline", __LINE__);
    if (fd >= 0)
    {
        kv_buf_t tx = {};
        kv_buf_t rx = {};
        kv_buf_t reply = {};
        for (int i = 0; i < 25; ++i)
        {
            char k[16] = {};
            char v[16] = {};
            auto klen = (size_t)snprintf(k, sizeof(k), "pipe:%d", i);
            auto vlen = (size_t)snprintf(v, sizeof(v), "val:%d", i);
            kv_slice_t sargs[3] = {
                {.data = "SET", .len = 3U},
                {.data = k, .len = klen},
                {.data = v, .len = vlen},
            };
            kv_slice_t gargs[2] = {
                {.data = "GET", .len = 3U},
                {.data = k, .len = klen},
            };
            check_true(kv_resp_encode_argv(&tx, sargs, 3U) == KV_OK, "encode pipe SET", __LINE__);
            check_true(kv_resp_encode_argv(&tx, gargs, 2U) == KV_OK, "encode pipe GET", __LINE__);
        }
        check_true(write_all(fd, kv_buf_data(&tx), kv_buf_len(&tx)), "write 50 pipelined cmds", __LINE__);
        for (int i = 0; i < 25; ++i)
        {
            char expected_get[32] = {};
            char v[16] = {};
            auto vlen = (size_t)snprintf(v, sizeof(v), "val:%d", i);
            (void)snprintf(expected_get, sizeof(expected_get), "$%zu\r\n%s\r\n", vlen, v);
            check_true(
                read_one_raw_frame(fd, &rx, &reply)
                && strcmp(kv_buf_data(&reply), "+OK\r\n") == 0,
                "pipeline SET reply +OK",
                __LINE__
            );
            check_true(
                read_one_raw_frame(fd, &rx, &reply)
                && strcmp(kv_buf_data(&reply), expected_get) == 0,
                "pipeline GET reply matches",
                __LINE__
            );
        }
        kv_buf_free(&tx);
        kv_buf_free(&rx);
        kv_buf_free(&reply);
        close(fd);
    }

    // 3. Unknown command containing CRLF cannot inject a second RESP2 frame
    fd = tcp_connect_loopback(master_port);
    check_true(fd >= 0, "connect master for CRLF test", __LINE__);
    if (fd >= 0)
    {
        kv_buf_t rx = {};
        kv_buf_t reply = {};
        constexpr char INJECT[] = "*1\r\n$16\r\nBAD\r\n+INJECTED\r\n\r\n";
        check_true(write_all(fd, INJECT, sizeof(INJECT) - 1U), "send CRLF unknown cmd", __LINE__);
        check_true(read_one_raw_frame(fd, &rx, &reply), "read error frame", __LINE__);
        check_true(strncmp(kv_buf_data(&reply), "-ERR", 4U) == 0, "reply is error frame", __LINE__);
        check_true(write_all(fd, "PING\r\n", 6U), "send follow-up PING", __LINE__);
        check_true(
            read_one_raw_frame(fd, &rx, &reply) && strcmp(kv_buf_data(&reply), "+PONG\r\n") == 0,
            "next frame is +PONG (no injected frame)",
            __LINE__
        );
        kv_buf_free(&rx);
        kv_buf_free(&reply);
        close(fd);
    }

    // 4. Self-replication rejected cleanly
    char pstr[16] = {};
    auto plen = (size_t)snprintf(pstr, sizeof(pstr), "%u", (unsigned)master_port);
    kv_slice_t self_args[3] = {
        {.data = "REPLICAOF", .len = 9U},
        {.data = "127.0.0.1", .len = 9U},
        {.data = pstr, .len = plen},
    };
    kv_buf_t raw = {};
    check_true(send_cmd_get_raw(master_port, self_args, 3U, &raw), "send self REPLICAOF", __LINE__);
    check_true(strncmp(kv_buf_data(&raw), "-ERR", 4U) == 0, "self REPLICAOF rejected", __LINE__);
    kv_slice_t info_args[1] = {{.data = "INFO", .len = 4U}};
    check_true(send_cmd_get_raw(master_port, info_args, 1U, &raw), "send INFO after self REPLICAOF", __LINE__);
    check_true(strstr(kv_buf_data(&raw), "role:master") != nullptr, "master stays role:master", __LINE__);
    kv_buf_free(&raw);
}

static void test_replication_sync_and_ttl(uint16_t master_port, uint16_t replica_port)
{
    printf("[ITEST] SYNC full snapshot (clears stale keys) + incremental SET/DEL/EXPIRE TTL...\n");
    kv_buf_t raw = {};

    // Seed master with k1 and k2 (EX 60)
    kv_slice_t m_k1[3] = {
        {.data = "SET", .len = 3U},
        {.data = "k1", .len = 2U},
        {.data = "v1", .len = 2U},
    };
    kv_slice_t m_k2[5] = {
        {.data = "SET", .len = 3U},
        {.data = "k2", .len = 2U},
        {.data = "v2", .len = 2U},
        {.data = "EX", .len = 2U},
        {.data = "60", .len = 2U},
    };
    check_true(send_cmd_get_raw(master_port, m_k1, 3U, &raw) && strcmp(kv_buf_data(&raw), "+OK\r\n") == 0,
               "master SET k1", __LINE__);
    check_true(send_cmd_get_raw(master_port, m_k2, 5U, &raw) && strcmp(kv_buf_data(&raw), "+OK\r\n") == 0,
               "master SET k2 EX 60", __LINE__);

    // Seed replica with stale key before REPLICAOF
    kv_slice_t r_stale[3] = {
        {.data = "SET", .len = 3U},
        {.data = "stale", .len = 5U},
        {.data = "oldval", .len = 6U},
    };
    check_true(send_cmd_get_raw(replica_port, r_stale, 3U, &raw) && strcmp(kv_buf_data(&raw), "+OK\r\n") == 0,
               "replica seed stale key", __LINE__);

    // Point replica at master
    char mport_str[16] = {};
    auto mplen = (size_t)snprintf(mport_str, sizeof(mport_str), "%u", (unsigned)master_port);
    kv_slice_t rep_args[3] = {
        {.data = "REPLICAOF", .len = 9U},
        {.data = "127.0.0.1", .len = 9U},
        {.data = mport_str, .len = mplen},
    };
    check_true(send_cmd_get_raw(replica_port, rep_args, 3U, &raw) && strcmp(kv_buf_data(&raw), "+OK\r\n") == 0,
               "replica REPLICAOF -> +OK", __LINE__);

    // Wait for initial SYNC snapshot to apply
    kv_slice_t get_k1[2] = {{.data = "GET", .len = 3U}, {.data = "k1", .len = 2U}};
    bool synced = false;
    for (int i = 0; i < 40; ++i)
    {
        if (send_cmd_get_raw(replica_port, get_k1, 2U, &raw)
            && strcmp(kv_buf_data(&raw), "$2\r\nv1\r\n") == 0)
        {
            synced = true;
            break;
        }
        sleep_ms(25);
    }
    check_true(synced, "replica synced k1 from master snapshot", __LINE__);

    // Stale key must have been cleared on +FULLRESYNC
    kv_slice_t get_stale[2] = {{.data = "GET", .len = 3U}, {.data = "stale", .len = 5U}};
    check_true(
        send_cmd_get_raw(replica_port, get_stale, 2U, &raw)
        && strcmp(kv_buf_data(&raw), "$-1\r\n") == 0,
        "stale key cleared by +FULLRESYNC",
        __LINE__
    );

    // TTL of k2 must be preserved on replica
    kv_slice_t ttl_k2[2] = {{.data = "TTL", .len = 3U}, {.data = "k2", .len = 2U}};
    check_true(send_cmd_get_raw(replica_port, ttl_k2, 2U, &raw), "replica TTL k2", __LINE__);
    auto ttl_val = strtol(kv_buf_data(&raw) + 1, nullptr, 10);
    check_true(ttl_val > 0 && ttl_val <= 60, "replica preserved k2 TTL (1..60)", __LINE__);

    // Incremental propagation: SET k3 EX 60, DEL k1, SET k4, EXPIRE k4 30, EXPIRE k3 0
    kv_slice_t m_k3[5] = {
        {.data = "SET", .len = 3U},
        {.data = "k3", .len = 2U},
        {.data = "v3", .len = 2U},
        {.data = "EX", .len = 2U},
        {.data = "60", .len = 2U},
    };
    kv_slice_t m_del_k1[2] = {{.data = "DEL", .len = 3U}, {.data = "k1", .len = 2U}};
    kv_slice_t m_k4[3] = {
        {.data = "SET", .len = 3U},
        {.data = "k4", .len = 2U},
        {.data = "v4", .len = 2U},
    };
    kv_slice_t m_exp_k4[3] = {
        {.data = "EXPIRE", .len = 6U},
        {.data = "k4", .len = 2U},
        {.data = "30", .len = 2U},
    };
    kv_slice_t m_exp_k3[3] = {
        {.data = "EXPIRE", .len = 6U},
        {.data = "k3", .len = 2U},
        {.data = "0", .len = 1U},
    };
    check_true(send_cmd_get_raw(master_port, m_k3, 5U, &raw), "inc SET k3 EX 60", __LINE__);
    check_true(send_cmd_get_raw(master_port, m_del_k1, 2U, &raw), "inc DEL k1", __LINE__);
    check_true(send_cmd_get_raw(master_port, m_k4, 3U, &raw), "inc SET k4", __LINE__);
    check_true(send_cmd_get_raw(master_port, m_exp_k4, 3U, &raw), "inc EXPIRE k4 30", __LINE__);
    check_true(send_cmd_get_raw(master_port, m_exp_k3, 3U, &raw), "inc EXPIRE k3 0", __LINE__);

    kv_slice_t get_k4[2] = {{.data = "GET", .len = 3U}, {.data = "k4", .len = 2U}};
    kv_slice_t get_k3[2] = {{.data = "GET", .len = 3U}, {.data = "k3", .len = 2U}};
    kv_slice_t ttl_k4[2] = {{.data = "TTL", .len = 3U}, {.data = "k4", .len = 2U}};
    bool inc_ok = false;
    for (int i = 0; i < 40; ++i)
    {
        bool k1_gone = send_cmd_get_raw(replica_port, get_k1, 2U, &raw)
            && strcmp(kv_buf_data(&raw), "$-1\r\n") == 0;
        bool k3_gone = send_cmd_get_raw(replica_port, get_k3, 2U, &raw)
            && strcmp(kv_buf_data(&raw), "$-1\r\n") == 0;
        bool k4_ok = send_cmd_get_raw(replica_port, get_k4, 2U, &raw)
            && strcmp(kv_buf_data(&raw), "$2\r\nv4\r\n") == 0;
        if (k1_gone && k3_gone && k4_ok)
        {
            inc_ok = true;
            break;
        }
        sleep_ms(25);
    }
    check_true(inc_ok, "incremental DEL/SET/EXPIRE propagated to replica", __LINE__);
    check_true(send_cmd_get_raw(replica_port, ttl_k4, 2U, &raw), "replica TTL k4", __LINE__);
    auto ttl4 = strtol(kv_buf_data(&raw) + 1, nullptr, 10);
    check_true(ttl4 > 0 && ttl4 <= 30, "replica preserved k4 EXPIRE TTL (1..30)", __LINE__);

    // INFO reports master_link_status:up after successful handshake
    kv_slice_t info_repl[2] = {{.data = "INFO", .len = 4U}, {.data = "replication", .len = 11U}};
    check_true(send_cmd_get_raw(replica_port, info_repl, 2U, &raw), "replica INFO replication", __LINE__);
    check_true(
        strstr(kv_buf_data(&raw), "master_link_status:up") != nullptr,
        "INFO replication shows master_link_status:up",
        __LINE__
    );
    kv_buf_free(&raw);
}

static void test_mock_master_err_rejects_handshake()
{
    printf("[ITEST] Mock master -ERR rejects SYNC handshake (never marks link up)...\n");
    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    check_true(lfd >= 0, "create mock master socket", __LINE__);
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check_true(bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) == 0, "bind mock master", __LINE__);
    check_true(listen(lfd, 4) == 0, "listen mock master", __LINE__);
    socklen_t alen = sizeof(addr);
    check_true(getsockname(lfd, (struct sockaddr*)&addr, &alen) == 0, "getsockname mock", __LINE__);
    uint16_t mock_port = ntohs(addr.sin_port);

    auto rep = spawn_server();
    check_true(rep.pid > 0 && rep.port > 0U, "spawn replica for mock master test", __LINE__);

    char mpstr[16] = {};
    auto mplen = (size_t)snprintf(mpstr, sizeof(mpstr), "%u", (unsigned)mock_port);
    kv_slice_t rep_args[3] = {
        {.data = "REPLICAOF", .len = 9U},
        {.data = "127.0.0.1", .len = 9U},
        {.data = mpstr, .len = mplen},
    };
    kv_buf_t raw = {};
    check_true(send_cmd_get_raw(rep.port, rep_args, 3U, &raw), "send REPLICAOF to mock master", __LINE__);

    struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
    (void)setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int cfd = accept(lfd, nullptr, nullptr);
    check_true(cfd >= 0, "mock master accepted replica", __LINE__);
    if (cfd >= 0)
    {
        char sync_buf[64] = {};
        auto n = read(cfd, sync_buf, sizeof(sync_buf));
        check_true(n > 0 && strstr(sync_buf, "SYNC") != nullptr, "mock master received SYNC", __LINE__);
        constexpr char ERR_REPLY[] = "-ERR auth required\r\n";
        check_true(write_all(cfd, ERR_REPLY, sizeof(ERR_REPLY) - 1U), "send -ERR to replica", __LINE__);
        sleep_ms(60);
        close(cfd);
    }

    kv_slice_t info_repl[2] = {{.data = "INFO", .len = 4U}, {.data = "replication", .len = 11U}};
    check_true(send_cmd_get_raw(rep.port, info_repl, 2U, &raw), "query replica INFO", __LINE__);
    check_true(
        strstr(kv_buf_data(&raw), "master_link_status:down") != nullptr,
        "mock master -ERR leaves master_link_status:down",
        __LINE__
    );

    kv_buf_free(&raw);
    stop_server(&rep);
    close(lfd);
}

static void test_cli_integration(const char* cli_path, uint16_t master_port, uint16_t replica_port)
{
    printf("[ITEST] CLI arg validation, --bench error detection & binary NUL escaping...\n");
    kv_buf_t out = {};

    char* bad_bench[] = {(char*)cli_path, (char*)"--bench", (char*)"-5", nullptr};
    check_true(run_cli_capture(bad_bench, &out) != 0, "--bench -5 exits non-zero", __LINE__);

    char* miss_port[] = {(char*)cli_path, (char*)"--port", nullptr};
    check_true(run_cli_capture(miss_port, &out) != 0, "missing --port arg exits non-zero", __LINE__);

    char* miss_host[] = {(char*)cli_path, (char*)"--host", nullptr};
    check_true(run_cli_capture(miss_host, &out) != 0, "missing --host arg exits non-zero", __LINE__);

    char* miss_bench[] = {(char*)cli_path, (char*)"--bench", nullptr};
    check_true(run_cli_capture(miss_bench, &out) != 0, "missing --bench arg exits non-zero", __LINE__);

    char* miss_pipe[] = {(char*)cli_path, (char*)"--pipeline", nullptr};
    check_true(run_cli_capture(miss_pipe, &out) != 0, "missing --pipeline arg exits non-zero", __LINE__);

    char rport_str[16] = {};
    (void)snprintf(rport_str, sizeof(rport_str), "%u", (unsigned)replica_port);
    char* bench_readonly[] = {
        (char*)cli_path,
        (char*)"--host",
        (char*)"127.0.0.1",
        (char*)"--port",
        rport_str,
        (char*)"--bench",
        (char*)"5",
        nullptr,
    };
    check_true(
        run_cli_capture(bench_readonly, &out) != 0,
        "--bench against read-only replica detects -READONLY and exits non-zero",
        __LINE__
    );

    char mport_str[16] = {};
    (void)snprintf(mport_str, sizeof(mport_str), "%u", (unsigned)master_port);
    char* bench_ok[] = {
        (char*)cli_path,
        (char*)"--host",
        (char*)"127.0.0.1",
        (char*)"--port",
        mport_str,
        (char*)"--bench",
        (char*)"20",
        (char*)"--pipeline",
        (char*)"4",
        nullptr,
    };
    check_true(
        run_cli_capture(bench_ok, &out) == 0
        && strstr(kv_buf_data(&out), "errors=0") != nullptr,
        "--bench against master succeeds with errors=0",
        __LINE__
    );

    // Binary value containing embedded NUL should be escaped as \x00 by CLI
    constexpr char BIN_VAL[] = {'a', '\0', 'b'};
    kv_slice_t set_bin[3] = {
        {.data = "SET", .len = 3U},
        {.data = "bin_cli", .len = 7U},
        {.data = BIN_VAL, .len = sizeof(BIN_VAL)},
    };
    kv_buf_t raw = {};
    check_true(send_cmd_get_raw(master_port, set_bin, 3U, &raw), "seed binary value", __LINE__);
    kv_buf_free(&raw);

    char* get_bin[] = {
        (char*)cli_path,
        (char*)"--host",
        (char*)"127.0.0.1",
        (char*)"--port",
        mport_str,
        (char*)"GET",
        (char*)"bin_cli",
        nullptr,
    };
    check_true(
        run_cli_capture(get_bin, &out) == 0
        && strstr(kv_buf_data(&out), "a\\x00b") != nullptr,
        "CLI escapes embedded NUL byte as \\x00",
        __LINE__
    );

    kv_buf_free(&out);
}

int main(int argc, char** argv)
{
    struct sigaction sa_ign = {};
    sa_ign.sa_handler = SIG_IGN;
    (void)sigemptyset(&sa_ign.sa_mask);
    (void)sigaction(SIGPIPE, &sa_ign, nullptr);

    const char* cli_path = (argc >= 2 && argv[1][0] != '\0') ? argv[1] : "./craft-kv-cli";

    auto master = spawn_server();
    auto replica = spawn_server();
    check_true(master.pid > 0 && master.port > 0U, "spawn master server", __LINE__);
    check_true(replica.pid > 0 && replica.port > 0U, "spawn replica server", __LINE__);

    if (master.pid > 0 && replica.pid > 0)
    {
        test_half_close_pipeline_and_sanitization(master.port);
        test_replication_sync_and_ttl(master.port, replica.port);
        test_cli_integration(cli_path, master.port, replica.port);
    }

    stop_server(&replica);
    stop_server(&master);

    test_mock_master_err_rejects_handshake();

    if (g_failures == 0)
    {
        printf("\nALL stage09_craft_kv_integration_test CHECKS PASSED!\n");
        return EXIT_SUCCESS;
    }
    fprintf(stderr, "\nstage09_craft_kv_integration_test FAILED with %d failure(s).\n", g_failures);
    return EXIT_FAILURE;
}
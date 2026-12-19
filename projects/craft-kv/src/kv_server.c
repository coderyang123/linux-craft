#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kv_server.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

constexpr int KV_SRV_MAX_EVENTS = 128;
constexpr int KV_SRV_BACKLOG = 512;
constexpr size_t KV_SRV_READ_CHUNK = 8'192U;
constexpr size_t KV_SRV_MAX_IN_BUF = 33'554'432U;
constexpr size_t KV_SRV_MAX_REPLICA_OUT_BUF = 67'108'864U;
constexpr size_t KV_SRV_MAX_CLIENTS = 4'096U;
constexpr uint32_t KV_SRV_RECONNECT_BASE_MS = 200U;
constexpr uint32_t KV_SRV_RECONNECT_MAX_MS = 5'000U;

enum KvConnKind : uint8_t
{
    KV_CONN_LISTENER = 0,
    KV_CONN_TIMER,
    KV_CONN_CLIENT,
    KV_CONN_MASTER_UPSTREAM,
};

struct kv_conn
{
    enum KvConnKind kind;
    int fd;
    kv_buf_t in_buf;
    kv_buf_t out_buf;
    bool is_replica;
    bool epoll_out_armed;
    bool connect_pending;
    bool handshake_done;
    bool quit_after_flush;
    bool closed;
    struct kv_conn* prev;
    struct kv_conn* next;
    struct kv_conn* close_next;
};

static volatile sig_atomic_t g_kv_signal_stop = 0;

static void kv_on_signal(int)
{
    g_kv_signal_stop = 1;
}

[[nodiscard]] static bool slice_eq_ci(kv_slice_t s, const char* lit)
{
    auto lit_len = strlen(lit);
    if (s.len != lit_len)
    {
        return false;
    }
    for (size_t i = 0; i < lit_len; ++i)
    {
        if (toupper((unsigned char)s.data[i]) != toupper((unsigned char)lit[i]))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] static bool slice_parse_i64(kv_slice_t s, int64_t* out)
{
    if (s.len == 0U || s.data == nullptr || out == nullptr)
    {
        return false;
    }
    size_t i = 0U;
    bool neg = false;
    if (s.data[0] == '-')
    {
        neg = true;
        i = 1U;
    }
    if (i >= s.len)
    {
        return false;
    }

    uint64_t acc = 0U;
    uint64_t limit = neg ? ((uint64_t)INT64_MAX + 1U) : (uint64_t)INT64_MAX;
    for (; i < s.len; ++i)
    {
        if (s.data[i] < '0' || s.data[i] > '9')
        {
            return false;
        }
        auto d = (uint64_t)(s.data[i] - '0');
        if (acc > (limit - d) / 10U)
        {
            return false;
        }
        acc = acc * 10U + d;
    }
    if (neg)
    {
        *out = (acc == (uint64_t)INT64_MAX + 1U) ? INT64_MIN : -(int64_t)acc;
    }
    else
    {
        *out = (int64_t)acc;
    }
    return true;
}

[[nodiscard]] static bool glob_match(
    const char* pat,
    size_t pat_len,
    const char* str,
    size_t str_len
)
{
    size_t p = 0U;
    size_t s = 0U;
    size_t star_p = SIZE_MAX;
    size_t star_s = 0U;

    while (s < str_len)
    {
        if (p < pat_len && (pat[p] == '?' || pat[p] == str[s]))
        {
            p++;
            s++;
        }
        else if (p < pat_len && pat[p] == '*')
        {
            star_p = p++;
            star_s = s;
        }
        else if (star_p != SIZE_MAX)
        {
            p = star_p + 1U;
            s = ++star_s;
        }
        else
        {
            return false;
        }
    }
    while (p < pat_len && pat[p] == '*')
    {
        p++;
    }
    return p == pat_len;
}

[[nodiscard]] static kv_conn_t* conn_create(enum KvConnKind kind, int fd)
{
    kv_conn_t* conn = calloc(1U, sizeof(kv_conn_t));
    if (conn == nullptr)
    {
        return nullptr;
    }
    conn->kind = kind;
    conn->fd = fd;
    kv_buf_init(&conn->in_buf);
    kv_buf_init(&conn->out_buf);
    return conn;
}

static void conn_update_epoll_out(kv_server_t* srv, kv_conn_t* conn, bool want_out)
{
    if (srv->epoll_fd < 0 || conn->fd < 0 || conn->closed)
    {
        return;
    }
    if (conn->epoll_out_armed == want_out)
    {
        return;
    }
    struct epoll_event ev = {};
    ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP | (want_out ? EPOLLOUT : 0U);
    ev.data.ptr = conn;
    if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_MOD, conn->fd, &ev) == 0)
    {
        conn->epoll_out_armed = want_out;
    }
}

static void srv_close_conn(kv_server_t* srv, kv_conn_t* conn)
{
    if (conn == nullptr || conn->closed)
    {
        return;
    }
    conn->closed = true;

    if (conn->fd >= 0)
    {
        if (srv->epoll_fd >= 0)
        {
            (void)epoll_ctl(srv->epoll_fd, EPOLL_CTL_DEL, conn->fd, nullptr);
        }
        close(conn->fd);
        conn->fd = -1;
    }

    if (conn->kind == KV_CONN_CLIENT)
    {
        if (conn->prev != nullptr)
        {
            conn->prev->next = conn->next;
        }
        else
        {
            srv->clients_head = conn->next;
        }
        if (conn->next != nullptr)
        {
            conn->next->prev = conn->prev;
        }
        conn->prev = nullptr;
        conn->next = nullptr;
        if (srv->client_count > 0U)
        {
            srv->client_count--;
        }
        if (conn->is_replica)
        {
            conn->is_replica = false;
            if (srv->replica_count > 0U)
            {
                srv->replica_count--;
            }
        }
    }
    else if (conn->kind == KV_CONN_MASTER_UPSTREAM)
    {
        if (srv->master_conn == conn)
        {
            srv->master_conn = nullptr;
            srv->master_handshake_done = false;
        }
    }

    conn->close_next = srv->closing_head;
    srv->closing_head = conn;
}

static void srv_reap_closed(kv_server_t* srv)
{
    auto cur = srv->closing_head;
    srv->closing_head = nullptr;
    while (cur != nullptr)
    {
        auto next = cur->close_next;
        kv_buf_free(&cur->in_buf);
        kv_buf_free(&cur->out_buf);
        free(cur);
        cur = next;
    }
}

static void conn_flush(kv_server_t* srv, kv_conn_t* conn)
{
    if (conn == nullptr || conn->closed || conn->fd < 0)
    {
        return;
    }

    while (kv_buf_len(&conn->out_buf) > 0U)
    {
        auto n = write(conn->fd, kv_buf_data(&conn->out_buf), kv_buf_len(&conn->out_buf));
        if (n > 0)
        {
            kv_buf_consume(&conn->out_buf, (size_t)n);
            continue;
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            conn_update_epoll_out(srv, conn, true);
            return;
        }
        srv_close_conn(srv, conn);
        return;
    }

    conn_update_epoll_out(srv, conn, false);
    if (conn->quit_after_flush)
    {
        srv_close_conn(srv, conn);
    }
}

enum KvStatus kv_server_encode_set_command(
    kv_buf_t* wire,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms
)
{
    if (expire_at_ms != KV_NO_EXPIRE)
    {
        auto now = kv_now_ms();
        if (expire_at_ms <= now)
        {
            // Never turn an already-expired key into an immortal 3-arg SET.
            kv_slice_t del_args[2] = {
                {.data = "DEL", .len = 3U},
                {.data = key, .len = key_len},
            };
            return kv_resp_encode_argv(wire, del_args, 2U);
        }
        char px_buf[32] = {};
        auto rem = expire_at_ms - now;
        auto pn = snprintf(px_buf, sizeof(px_buf), "%" PRId64, rem);
        if (pn < 0 || (size_t)pn >= sizeof(px_buf))
        {
            return KV_ERR_INVALID;
        }
        kv_slice_t args[5] = {
            {.data = "SET", .len = 3U},
            {.data = key, .len = key_len},
            {.data = val, .len = val_len},
            {.data = "PX", .len = 2U},
            {.data = px_buf, .len = (size_t)pn},
        };
        return kv_resp_encode_argv(wire, args, 5U);
    }

    kv_slice_t args[3] = {
        {.data = "SET", .len = 3U},
        {.data = key, .len = key_len},
        {.data = val, .len = val_len},
    };
    return kv_resp_encode_argv(wire, args, 3U);
}

static void srv_propagate_bytes(kv_server_t* srv, const char* data, size_t len)
{
    if (srv->replica_count == 0U || len == 0U)
    {
        return;
    }
    auto cur = srv->clients_head;
    while (cur != nullptr)
    {
        auto next = cur->next;
        if (!cur->closed && cur->is_replica)
        {
            auto out_len = kv_buf_len(&cur->out_buf);
            if (out_len > KV_SRV_MAX_REPLICA_OUT_BUF
                || len > KV_SRV_MAX_REPLICA_OUT_BUF - out_len
                || kv_buf_append(&cur->out_buf, data, len) != KV_OK)
            {
                srv_close_conn(srv, cur);
            }
            else
            {
                conn_flush(srv, cur);
            }
        }
        cur = next;
    }
}

static void srv_propagate_set(
    kv_server_t* srv,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms
)
{
    if (srv->replica_count == 0U)
    {
        return;
    }
    kv_buf_t wire = {};
    if (kv_server_encode_set_command(&wire, key, key_len, val, val_len, expire_at_ms) == KV_OK)
    {
        srv_propagate_bytes(srv, kv_buf_data(&wire), kv_buf_len(&wire));
    }
    kv_buf_free(&wire);
}

static void srv_propagate_del(kv_server_t* srv, const char* key, size_t key_len)
{
    if (srv->replica_count == 0U)
    {
        return;
    }
    kv_buf_t wire = {};
    kv_slice_t args[2] = {
        {.data = "DEL", .len = 3U},
        {.data = key, .len = key_len},
    };
    if (kv_resp_encode_argv(&wire, args, 2U) == KV_OK)
    {
        srv_propagate_bytes(srv, kv_buf_data(&wire), kv_buf_len(&wire));
    }
    kv_buf_free(&wire);
}

typedef struct keys_collect_ctx
{
    const char* pattern;
    size_t pat_len;
    kv_buf_t items;
    size_t count;
    bool ok;
} keys_collect_ctx_t;

static bool keys_collect_cb(
    const char* key,
    size_t key_len,
    const char*,
    size_t,
    int64_t,
    void* raw_ctx
)
{
    auto ctx = (keys_collect_ctx_t*)raw_ctx;
    if (ctx->pattern != nullptr && !glob_match(ctx->pattern, ctx->pat_len, key, key_len))
    {
        return true;
    }
    if (kv_resp_write_bulk(&ctx->items, key, key_len) != KV_OK)
    {
        ctx->ok = false;
        return false;
    }
    ctx->count++;
    return true;
}

static void write_info_reply(const kv_server_t* srv, kv_slice_t section, kv_buf_t* out)
{
    if (out == nullptr)
    {
        return;
    }
    bool all = (section.len == 0U) || slice_eq_ci(section, "all")
        || slice_eq_ci(section, "default");
    bool inc_server = all || slice_eq_ci(section, "server");
    bool inc_clients = all || slice_eq_ci(section, "clients");
    bool inc_stats = all || slice_eq_ci(section, "stats");
    bool inc_repl = all || slice_eq_ci(section, "replication");
    bool inc_keyspace = all || slice_eq_ci(section, "keyspace");
    bool inc_persist = all || slice_eq_ci(section, "persistence");
    if (!inc_server && !inc_clients && !inc_stats && !inc_repl && !inc_keyspace && !inc_persist)
    {
        (void)kv_resp_write_error(out, "ERR unknown INFO section");
        return;
    }

    auto uptime_sec = (kv_monotonic_ms() - srv->start_mono_ms) / 1'000;
    if (uptime_sec < 0)
    {
        uptime_sec = 0;
    }

    kv_buf_t info = {};
    char line[512] = {};
    if (inc_server)
    {
        auto n = snprintf(
            line,
            sizeof(line),
            "# Server\r\n"
            "craft_kv_version:1.0.0\r\n"
            "tcp_port:%u\r\n"
            "uptime_in_seconds:%" PRId64 "\r\n",
            (unsigned)srv->port,
            uptime_sec
        );
        if (n > 0 && (size_t)n < sizeof(line))
        {
            (void)kv_buf_append(&info, line, (size_t)n);
        }
    }
    if (inc_clients)
    {
        auto n = snprintf(
            line,
            sizeof(line),
            "# Clients\r\n"
            "connected_clients:%zu\r\n",
            srv->client_count
        );
        if (n > 0 && (size_t)n < sizeof(line))
        {
            (void)kv_buf_append(&info, line, (size_t)n);
        }
    }
    if (inc_stats)
    {
        auto n = snprintf(
            line,
            sizeof(line),
            "# Stats\r\n"
            "total_commands_processed:%" PRIu64 "\r\n"
            "expired_keys:%" PRIu64 "\r\n",
            srv->commands_processed,
            srv->dict.expired_keys
        );
        if (n > 0 && (size_t)n < sizeof(line))
        {
            (void)kv_buf_append(&info, line, (size_t)n);
        }
    }
    if (inc_repl)
    {
        auto n = snprintf(
            line,
            sizeof(line),
            "# Replication\r\n"
            "role:%s\r\n"
            "connected_replicas:%zu\r\n",
            srv->role == KV_ROLE_MASTER ? "master" : "replica",
            srv->replica_count
        );
        if (n > 0 && (size_t)n < sizeof(line))
        {
            (void)kv_buf_append(&info, line, (size_t)n);
        }
        if (srv->role == KV_ROLE_REPLICA)
        {
            auto rn = snprintf(
                line,
                sizeof(line),
                "master_host:%s\r\n"
                "master_port:%u\r\n"
                "master_link_status:%s\r\n",
                srv->master_host,
                (unsigned)srv->master_port,
                (srv->master_conn != nullptr && !srv->master_conn->closed
                    && !srv->master_conn->connect_pending && srv->master_handshake_done)
                    ? "up"
                    : "down"
            );
            if (rn > 0 && (size_t)rn < sizeof(line))
            {
                (void)kv_buf_append(&info, line, (size_t)rn);
            }
        }
    }
    if (inc_keyspace)
    {
        auto n = snprintf(
            line,
            sizeof(line),
            "# Keyspace\r\n"
            "keys:%zu\r\n"
            "rehashing:%d\r\n",
            kv_dict_count(&srv->dict),
            kv_dict_is_rehashing(&srv->dict) ? 1 : 0
        );
        if (n > 0 && (size_t)n < sizeof(line))
        {
            (void)kv_buf_append(&info, line, (size_t)n);
        }
    }
    if (inc_persist)
    {
        auto n = snprintf(
            line,
            sizeof(line),
            "# Persistence\r\n"
            "wal_bytes_written:%" PRIu64 "\r\n",
            srv->wal.bytes_written
        );
        if (n > 0 && (size_t)n < sizeof(line))
        {
            (void)kv_buf_append(&info, line, (size_t)n);
        }
    }

    (void)kv_resp_write_bulk(out, kv_buf_data(&info), kv_buf_len(&info));
    kv_buf_free(&info);
}

static void reply_simple(kv_buf_t* out, const char* msg)
{
    if (out != nullptr)
    {
        (void)kv_resp_write_simple(out, msg);
    }
}

static void reply_error(kv_buf_t* out, const char* err)
{
    if (out != nullptr)
    {
        (void)kv_resp_write_error(out, err);
    }
}

static void reply_int(kv_buf_t* out, int64_t val)
{
    if (out != nullptr)
    {
        (void)kv_resp_write_int(out, val);
    }
}

void kv_server_exec_command(
    kv_server_t* srv,
    const kv_slice_t* argv,
    size_t argc,
    bool from_master,
    kv_buf_t* out
)
{
    if (srv == nullptr || argv == nullptr || argc == 0U)
    {
        return;
    }

    srv->commands_processed++;
    auto cmd = argv[0];

    if (slice_eq_ci(cmd, "PING"))
    {
        if (argc == 1U)
        {
            reply_simple(out, "PONG");
        }
        else if (argc == 2U)
        {
            if (out != nullptr)
            {
                (void)kv_resp_write_bulk(out, argv[1].data, argv[1].len);
            }
        }
        else
        {
            reply_error(out, "ERR wrong number of arguments for 'PING' command");
        }
        return;
    }

    if (slice_eq_ci(cmd, "SET"))
    {
        if (!from_master && srv->role == KV_ROLE_REPLICA)
        {
            reply_error(out, "READONLY You can't write against a read only replica.");
            return;
        }
        if (argc != 3U && argc != 5U)
        {
            reply_error(out, "ERR wrong number of arguments for 'SET' command");
            return;
        }

        int64_t expire_at_ms = KV_NO_EXPIRE;
        if (argc == 5U)
        {
            int64_t ttl_val = 0;
            if (!slice_parse_i64(argv[4], &ttl_val) || ttl_val <= 0)
            {
                reply_error(out, "ERR invalid expire time in 'SET' command");
                return;
            }
            auto now = kv_now_ms();
            if (slice_eq_ci(argv[3], "EX"))
            {
                if (ttl_val > (INT64_MAX - now) / 1'000)
                {
                    reply_error(out, "ERR invalid expire time in 'SET' command");
                    return;
                }
                expire_at_ms = now + ttl_val * 1'000;
            }
            else if (slice_eq_ci(argv[3], "PX"))
            {
                if (ttl_val > (INT64_MAX - now))
                {
                    reply_error(out, "ERR invalid expire time in 'SET' command");
                    return;
                }
                expire_at_ms = now + ttl_val;
            }
            else
            {
                reply_error(out, "ERR syntax error");
                return;
            }
        }

        // WAL-first consistency: persist before mutating memory or propagating to replicas.
        if (kv_wal_append_set(
                &srv->wal, argv[1].data, argv[1].len, argv[2].data, argv[2].len, expire_at_ms
            )
            != KV_OK)
        {
            reply_error(out, "ERR WAL write failed");
            return;
        }
        auto rc = kv_dict_set(
            &srv->dict, argv[1].data, argv[1].len, argv[2].data, argv[2].len, expire_at_ms
        );
        if (rc != KV_OK)
        {
            reply_error(out, "ERR failed to store key");
            return;
        }
        srv_propagate_set(
            srv, argv[1].data, argv[1].len, argv[2].data, argv[2].len, expire_at_ms
        );
        reply_simple(out, "OK");
        return;
    }

    if (slice_eq_ci(cmd, "GET"))
    {
        if (argc != 2U)
        {
            reply_error(out, "ERR wrong number of arguments for 'GET' command");
            return;
        }
        kv_slice_t val = {};
        if (kv_dict_get(&srv->dict, argv[1].data, argv[1].len, &val) == KV_OK)
        {
            if (out != nullptr)
            {
                (void)kv_resp_write_bulk(out, val.data, val.len);
            }
        }
        else if (out != nullptr)
        {
            (void)kv_resp_write_null_bulk(out);
        }
        return;
    }

    if (slice_eq_ci(cmd, "DEL"))
    {
        if (!from_master && srv->role == KV_ROLE_REPLICA)
        {
            reply_error(out, "READONLY You can't write against a read only replica.");
            return;
        }
        if (argc < 2U)
        {
            reply_error(out, "ERR wrong number of arguments for 'DEL' command");
            return;
        }
        int64_t deleted = 0;
        for (size_t i = 1; i < argc; ++i)
        {
            if (!kv_dict_exists(&srv->dict, argv[i].data, argv[i].len))
            {
                continue;
            }
            // WAL-first: append DEL before deleting from memory/replicas.
            if (kv_wal_append_del(&srv->wal, argv[i].data, argv[i].len) != KV_OK)
            {
                reply_error(out, "ERR WAL write failed");
                return;
            }
            if (kv_dict_del(&srv->dict, argv[i].data, argv[i].len))
            {
                srv_propagate_del(srv, argv[i].data, argv[i].len);
                deleted++;
            }
        }
        reply_int(out, deleted);
        return;
    }

    if (slice_eq_ci(cmd, "EXISTS"))
    {
        if (argc < 2U)
        {
            reply_error(out, "ERR wrong number of arguments for 'EXISTS' command");
            return;
        }
        int64_t count = 0;
        for (size_t i = 1; i < argc; ++i)
        {
            if (kv_dict_exists(&srv->dict, argv[i].data, argv[i].len))
            {
                count++;
            }
        }
        reply_int(out, count);
        return;
    }

    if (slice_eq_ci(cmd, "EXPIRE"))
    {
        if (!from_master && srv->role == KV_ROLE_REPLICA)
        {
            reply_error(out, "READONLY You can't write against a read only replica.");
            return;
        }
        if (argc != 3U)
        {
            reply_error(out, "ERR wrong number of arguments for 'EXPIRE' command");
            return;
        }
        int64_t seconds = 0;
        if (!slice_parse_i64(argv[2], &seconds))
        {
            reply_error(out, "ERR value is not an integer or out of range");
            return;
        }

        kv_slice_t val = {};
        if (kv_dict_get(&srv->dict, argv[1].data, argv[1].len, &val) != KV_OK)
        {
            reply_int(out, 0);
            return;
        }

        if (seconds <= 0)
        {
            // WAL-first: append DEL before deleting from memory/replicas.
            if (kv_wal_append_del(&srv->wal, argv[1].data, argv[1].len) != KV_OK)
            {
                reply_error(out, "ERR WAL write failed");
                return;
            }
            (void)kv_dict_del(&srv->dict, argv[1].data, argv[1].len);
            srv_propagate_del(srv, argv[1].data, argv[1].len);
            reply_int(out, 1);
            return;
        }
        auto now = kv_now_ms();
        if (seconds > (INT64_MAX - now) / 1'000)
        {
            reply_error(out, "ERR invalid expire time in 'EXPIRE' command");
            return;
        }

        auto expire_at_ms = now + seconds * 1'000;
        // WAL-first: persist updated TTL before mutating memory/replicas.
        if (kv_wal_append_set(
                &srv->wal, argv[1].data, argv[1].len, val.data, val.len, expire_at_ms
            )
            != KV_OK)
        {
            reply_error(out, "ERR WAL write failed");
            return;
        }
        if (!kv_dict_expire(&srv->dict, argv[1].data, argv[1].len, expire_at_ms))
        {
            reply_int(out, 0);
            return;
        }
        srv_propagate_set(srv, argv[1].data, argv[1].len, val.data, val.len, expire_at_ms);
        reply_int(out, 1);
        return;
    }

    if (slice_eq_ci(cmd, "TTL"))
    {
        if (argc != 2U)
        {
            reply_error(out, "ERR wrong number of arguments for 'TTL' command");
            return;
        }
        auto ttl_ms = kv_dict_ttl_ms(&srv->dict, argv[1].data, argv[1].len);
        if (ttl_ms < 0)
        {
            reply_int(out, ttl_ms);
        }
        else
        {
            reply_int(out, (ttl_ms + 500) / 1'000);
        }
        return;
    }

    if (slice_eq_ci(cmd, "DBSIZE"))
    {
        if (argc != 1U)
        {
            reply_error(out, "ERR wrong number of arguments for 'DBSIZE' command");
            return;
        }
        reply_int(out, (int64_t)kv_dict_count(&srv->dict));
        return;
    }

    if (slice_eq_ci(cmd, "KEYS"))
    {
        if (argc > 2U)
        {
            reply_error(out, "ERR wrong number of arguments for 'KEYS' command");
            return;
        }
        if (out == nullptr)
        {
            return;
        }
        keys_collect_ctx_t ctx = {
            .pattern = argc == 2U ? argv[1].data : nullptr,
            .pat_len = argc == 2U ? argv[1].len : 0U,
            .items = {},
            .count = 0U,
            .ok = true,
        };
        (void)kv_dict_foreach(&srv->dict, keys_collect_cb, &ctx);
        if (!ctx.ok)
        {
            kv_buf_free(&ctx.items);
            reply_error(out, "ERR out of memory");
            return;
        }
        if (kv_resp_write_array_header(out, ctx.count) == KV_OK && kv_buf_len(&ctx.items) > 0U)
        {
            (void)kv_buf_append(out, kv_buf_data(&ctx.items), kv_buf_len(&ctx.items));
        }
        kv_buf_free(&ctx.items);
        return;
    }

    if (slice_eq_ci(cmd, "BGREWRITE"))
    {
        if (argc != 1U)
        {
            reply_error(out, "ERR wrong number of arguments for 'BGREWRITE' command");
            return;
        }
        // NOTE: This single-threaded server runs synchronous atomic compaction (write temp file,
        // fsync, atomic rename, fsync dir), pausing the event loop briefly while rewriting.
        if (srv->epoll_fd >= 0)
        {
            fprintf(
                stderr,
                "[craft-kv] INFO: BGREWRITE running synchronous atomic WAL compaction "
                "(event loop paused briefly)\n"
            );
        }
        auto rc = kv_wal_compact(&srv->wal, &srv->dict);
        if (rc != KV_OK)
        {
            reply_error(out, "ERR WAL compaction failed");
        }
        else
        {
            reply_simple(out, "OK");
        }
        return;
    }

    if (slice_eq_ci(cmd, "INFO"))
    {
        if (argc > 2U)
        {
            reply_error(out, "ERR wrong number of arguments for 'INFO' command");
            return;
        }
        kv_slice_t section = argc == 2U ? argv[1] : (kv_slice_t)
        {
        };
        write_info_reply(srv, section, out);
        return;
    }

    if (slice_eq_ci(cmd, "REPLICAOF"))
    {
        if (argc != 3U)
        {
            reply_error(out, "ERR wrong number of arguments for 'REPLICAOF' command");
            return;
        }
        if (slice_eq_ci(argv[1], "NO") && slice_eq_ci(argv[2], "ONE"))
        {
            kv_server_clear_replicaof(srv);
            reply_simple(out, "OK");
            return;
        }
        if (argv[1].len == 0U || argv[1].len >= KV_MAX_HOST_LEN)
        {
            reply_error(out, "ERR invalid master host");
            return;
        }
        int64_t port = 0;
        if (!slice_parse_i64(argv[2], &port) || port <= 0 || port > 65'535)
        {
            reply_error(out, "ERR invalid master port");
            return;
        }
        char host[KV_MAX_HOST_LEN] = {};
        memcpy(host, argv[1].data, argv[1].len);
        host[argv[1].len] = '\0';
        auto rc = kv_server_set_replicaof(srv, host, (uint16_t)port);
        if (rc != KV_OK)
        {
            reply_error(out, "ERR failed to connect to master");
        }
        else
        {
            reply_simple(out, "OK");
        }
        return;
    }

    char safe_name[65] = {};
    auto name_len = cmd.len < 64U ? cmd.len : 64U;
    for (size_t i = 0; i < name_len; ++i)
    {
        auto ch = cmd.data[i];
        safe_name[i] = (char)((ch == '\r' || ch == '\n' || ch == '\0') ? ' ' : ch);
    }
    safe_name[name_len] = '\0';

    char err_msg[128] = {};
    (void)snprintf(err_msg, sizeof(err_msg), "ERR unknown command '%s'", safe_name);
    reply_error(out, err_msg);
}

static bool sync_snapshot_cb(
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms,
    void* raw_conn
)
{
    auto conn = (kv_conn_t*)raw_conn;
    kv_buf_t wire = {};
    auto rc = kv_server_encode_set_command(&wire, key, key_len, val, val_len, expire_at_ms);
    if (rc != KV_OK)
    {
        kv_buf_free(&wire);
        return false;
    }
    auto cur_len = kv_buf_len(&conn->out_buf);
    auto wire_len = kv_buf_len(&wire);
    if (cur_len > KV_SRV_MAX_REPLICA_OUT_BUF
        || wire_len > KV_SRV_MAX_REPLICA_OUT_BUF - cur_len
        || kv_buf_append(&conn->out_buf, kv_buf_data(&wire), wire_len) != KV_OK)
    {
        kv_buf_free(&wire);
        return false;
    }
    kv_buf_free(&wire);
    return true;
}

static void handle_client_command(
    kv_server_t* srv,
    kv_conn_t* conn,
    const kv_slice_t* argv,
    size_t argc
)
{
    if (argc == 0U)
    {
        return;
    }
    auto cmd = argv[0];

    if (slice_eq_ci(cmd, "QUIT"))
    {
        srv->commands_processed++;
        (void)kv_resp_write_simple(&conn->out_buf, "OK");
        conn->quit_after_flush = true;
        return;
    }

    if (slice_eq_ci(cmd, "SYNC"))
    {
        srv->commands_processed++;
        if (!conn->is_replica)
        {
            conn->is_replica = true;
            srv->replica_count++;
        }
        if (kv_resp_write_simple(&conn->out_buf, "FULLRESYNC") != KV_OK
            || !kv_dict_foreach(&srv->dict, sync_snapshot_cb, conn))
        {
            srv_close_conn(srv, conn);
        }
        return;
    }

    kv_server_exec_command(srv, argv, argc, false, &conn->out_buf);
}

static void srv_schedule_master_reconnect(kv_server_t* srv)
{
    srv->master_handshake_done = false;
    if (srv->role != KV_ROLE_REPLICA || srv->master_host[0] == '\0' || srv->master_port == 0U)
    {
        return;
    }
    if (srv->reconnect_backoff_ms == 0U)
    {
        srv->reconnect_backoff_ms = KV_SRV_RECONNECT_BASE_MS;
    }
    else if (srv->reconnect_backoff_ms < KV_SRV_RECONNECT_MAX_MS)
    {
        auto next = srv->reconnect_backoff_ms * 2U;
        srv->reconnect_backoff_ms =
            next > KV_SRV_RECONNECT_MAX_MS ? KV_SRV_RECONNECT_MAX_MS : next;
    }
    srv->reconnect_at_ms = kv_monotonic_ms() + (int64_t)srv->reconnect_backoff_ms;
}

static void handle_client_read(kv_server_t* srv, kv_conn_t* conn)
{
    char tmp[KV_SRV_READ_CHUNK] = {};
    bool peer_eof = false;
    for (;;)
    {
        auto n = read(conn->fd, tmp, sizeof(tmp));
        if (n > 0)
        {
            auto cur_len = kv_buf_len(&conn->in_buf);
            if (cur_len > KV_SRV_MAX_IN_BUF || (size_t)n > KV_SRV_MAX_IN_BUF - cur_len)
            {
                (void)kv_resp_write_error(&conn->out_buf, "ERR input buffer limit exceeded");
                conn->quit_after_flush = true;
                conn_flush(srv, conn);
                return;
            }
            if (kv_buf_append(&conn->in_buf, tmp, (size_t)n) != KV_OK)
            {
                srv_close_conn(srv, conn);
                return;
            }
            continue;
        }
        if (n == 0)
        {
            // Half-close/EOF: still parse all buffered complete commands and flush replies.
            peer_eof = true;
            break;
        }
        if (errno == EINTR)
        {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            break;
        }
        srv_close_conn(srv, conn);
        return;
    }

    kv_resp_cmd_t cmd = {};
    kv_resp_cmd_init(&cmd);

    while (kv_buf_len(&conn->in_buf) > 0U && !conn->closed && !conn->quit_after_flush)
    {
        auto status = kv_resp_parse_command(
            kv_buf_data(&conn->in_buf), kv_buf_len(&conn->in_buf), &cmd
        );
        if (status == KV_RESP_INCOMPLETE)
        {
            break;
        }
        if (status == KV_RESP_ERROR)
        {
            (void)kv_resp_write_error(&conn->out_buf, "ERR protocol error");
            conn->quit_after_flush = true;
            break;
        }
        if (cmd.argc > 0U)
        {
            handle_client_command(srv, conn, cmd.argv, cmd.argc);
        }
        kv_buf_consume(&conn->in_buf, cmd.consumed);
    }

    kv_resp_cmd_free(&cmd);
    if (peer_eof && !conn->closed)
    {
        conn->quit_after_flush = true;
    }
    if (!conn->closed && (kv_buf_len(&conn->out_buf) > 0U || conn->quit_after_flush))
    {
        conn_flush(srv, conn);
    }
}

static void handle_master_read(kv_server_t* srv, kv_conn_t* conn)
{
    char tmp[KV_SRV_READ_CHUNK] = {};
    bool peer_eof = false;
    for (;;)
    {
        auto n = read(conn->fd, tmp, sizeof(tmp));
        if (n > 0)
        {
            auto cur_len = kv_buf_len(&conn->in_buf);
            if (cur_len > KV_SRV_MAX_IN_BUF || (size_t)n > KV_SRV_MAX_IN_BUF - cur_len)
            {
                srv_close_conn(srv, conn);
                srv_schedule_master_reconnect(srv);
                return;
            }
            if (kv_buf_append(&conn->in_buf, tmp, (size_t)n) != KV_OK)
            {
                srv_close_conn(srv, conn);
                srv_schedule_master_reconnect(srv);
                return;
            }
            continue;
        }
        if (n == 0)
        {
            // Drain any complete buffered replication commands before disconnecting.
            peer_eof = true;
            break;
        }
        if (errno == EINTR)
        {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            break;
        }
        srv_close_conn(srv, conn);
        srv_schedule_master_reconnect(srv);
        return;
    }

    kv_resp_cmd_t cmd = {};
    kv_resp_cmd_init(&cmd);

    while (kv_buf_len(&conn->in_buf) > 0U && !conn->closed)
    {
        auto data = kv_buf_data(&conn->in_buf);
        auto avail = kv_buf_len(&conn->in_buf);
        auto lead = data[0];
        if (lead == '+' || lead == '-')
        {
            const char* nl = memchr(data, '\n', avail);
            if (nl == nullptr)
            {
                if (avail > KV_MAX_INLINE_LEN)
                {
                    srv_close_conn(srv, conn);
                    srv_schedule_master_reconnect(srv);
                }
                break;
            }
            auto line_end = (size_t)(nl - data);
            auto consumed = line_end + 1U;
            if (line_end > 0U && data[line_end - 1U] == '\r')
            {
                line_end--;
            }

            if (lead == '-')
            {
                fprintf(
                    stderr,
                    "[craft-kv] master rejected SYNC handshake: %.*s\n",
                    (int)(line_end > 128U ? 128U : line_end),
                    data
                );
                conn->handshake_done = false;
                srv_close_conn(srv, conn);
                srv_schedule_master_reconnect(srv);
                break;
            }

            auto payload_len = line_end - 1U;
            auto payload = data + 1U;
            bool is_fullresync =
                (payload_len == 10U && memcmp(payload, "FULLRESYNC", 10U) == 0)
                || (payload_len > 10U && memcmp(payload, "FULLRESYNC ", 11U) == 0);
            if (!is_fullresync)
            {
                fprintf(
                    stderr,
                    "[craft-kv] unexpected master handshake reply: %.*s\n",
                    (int)(line_end > 128U ? 128U : line_end),
                    data
                );
                conn->handshake_done = false;
                srv_close_conn(srv, conn);
                srv_schedule_master_reconnect(srv);
                break;
            }

            // Replace stale replica dataset before applying master's full snapshot.
            kv_dict_destroy(&srv->dict);
            if (kv_dict_init(&srv->dict) != KV_OK)
            {
                srv_close_conn(srv, conn);
                srv_schedule_master_reconnect(srv);
                break;
            }
            (void)kv_wal_compact(&srv->wal, &srv->dict);
            conn->handshake_done = true;
            srv->master_handshake_done = true;
            srv->reconnect_backoff_ms = 0U;
            srv->reconnect_at_ms = 0;
            kv_buf_consume(&conn->in_buf, consumed);
            continue;
        }

        auto status = kv_resp_parse_command(data, avail, &cmd);
        if (status == KV_RESP_INCOMPLETE)
        {
            break;
        }
        if (status == KV_RESP_ERROR)
        {
            srv_close_conn(srv, conn);
            srv_schedule_master_reconnect(srv);
            break;
        }
        if (cmd.argc > 0U)
        {
            kv_server_exec_command(srv, cmd.argv, cmd.argc, true, nullptr);
        }
        kv_buf_consume(&conn->in_buf, cmd.consumed);
    }

    kv_resp_cmd_free(&cmd);
    if (peer_eof && !conn->closed)
    {
        srv_close_conn(srv, conn);
        srv_schedule_master_reconnect(srv);
    }
}

static void handle_accept(kv_server_t* srv)
{
    srv->accept_paused = false;
    for (;;)
    {
        if (srv->client_count >= KV_SRV_MAX_CLIENTS)
        {
            srv->accept_paused = true;
            break;
        }

        struct sockaddr_storage peer = {};
        socklen_t peer_len = sizeof(peer);
        auto cfd = accept4(
            srv->listen_fd,
            (struct sockaddr*)&peer,
            &peer_len,
            SOCK_NONBLOCK | SOCK_CLOEXEC
        );
        if (cfd < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                break;
            }
            if (errno == EMFILE || errno == ENFILE)
            {
                // Pause accepting under fd pressure; retried on the timer tick.
                srv->accept_paused = true;
                break;
            }
            break;
        }

        int one = 1;
        (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        auto conn = conn_create(KV_CONN_CLIENT, cfd);
        if (conn == nullptr)
        {
            close(cfd);
            continue;
        }

        struct epoll_event ev = {};
        ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP;
        ev.data.ptr = conn;
        if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, cfd, &ev) < 0)
        {
            close(cfd);
            free(conn);
            continue;
        }

        conn->next = srv->clients_head;
        if (srv->clients_head != nullptr)
        {
            srv->clients_head->prev = conn;
        }
        srv->clients_head = conn;
        srv->client_count++;
    }
}

[[nodiscard]] static enum KvStatus connect_to_master(
    kv_server_t* srv,
    const char* host,
    uint16_t port
);

static void handle_timer(kv_server_t* srv)
{
    uint64_t expirations = 0U;
    for (;;)
    {
        auto n = read(srv->timer_fd, &expirations, sizeof(expirations));
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }
        if (n == 0)
        {
            break;
        }
    }

    if (srv->accept_paused)
    {
        handle_accept(srv);
    }

    if (srv->role == KV_ROLE_REPLICA && srv->master_conn == nullptr
        && srv->master_host[0] != '\0' && srv->master_port > 0U
        && srv->reconnect_at_ms > 0 && kv_monotonic_ms() >= srv->reconnect_at_ms)
    {
        if (connect_to_master(srv, srv->master_host, srv->master_port) != KV_OK)
        {
            srv_schedule_master_reconnect(srv);
        }
    }

    (void)kv_dict_active_expire_cycle(&srv->dict, KV_ACTIVE_EXPIRE_SAMPLES);
    kv_wal_maybe_sync(&srv->wal);
}

[[nodiscard]] static int create_listen_socket(const char* bind_addr, uint16_t port)
{
    bool is_ipv6 = (bind_addr != nullptr && strchr(bind_addr, ':') != nullptr);
    int family = is_ipv6 ? AF_INET6 : AF_INET;
    auto fd = socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        return -1;
    }

    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));

    if (is_ipv6)
    {
        struct sockaddr_in6 addr6 = {};
        addr6.sin6_family = AF_INET6;
        addr6.sin6_port = htons(port);
        if (strcmp(bind_addr, "::") == 0)
        {
            addr6.sin6_addr = in6addr_any;
        }
        else if (inet_pton(AF_INET6, bind_addr, &addr6.sin6_addr) != 1)
        {
            close(fd);
            return -1;
        }
        if (bind(fd, (struct sockaddr*)&addr6, sizeof(addr6)) < 0)
        {
            close(fd);
            return -1;
        }
    }
    else
    {
        struct sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (bind_addr == nullptr || bind_addr[0] == '\0' || strcmp(bind_addr, "0.0.0.0") == 0)
        {
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
        }
        else if (inet_pton(AF_INET, bind_addr, &addr.sin_addr) != 1)
        {
            close(fd);
            return -1;
        }
        if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0)
        {
            close(fd);
            return -1;
        }
    }

    if (listen(fd, KV_SRV_BACKLOG) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

[[nodiscard]] static int create_tick_timerfd(uint32_t interval_ms)
{
    auto tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0)
    {
        return -1;
    }
    struct itimerspec its = {};
    its.it_interval.tv_sec = (time_t)(interval_ms / 1'000U);
    its.it_interval.tv_nsec = (long)((interval_ms % 1'000U) * 1'000'000U);
    its.it_value = its.it_interval;
    if (timerfd_settime(tfd, 0, &its, nullptr) < 0)
    {
        close(tfd);
        return -1;
    }
    return tfd;
}

[[nodiscard]] static bool queue_sync_handshake(kv_server_t* srv, kv_conn_t* master_conn)
{
    kv_slice_t sync_arg = {.data = "SYNC", .len = 4U};
    if (kv_resp_encode_argv(&master_conn->out_buf, &sync_arg, 1U) != KV_OK)
    {
        srv_close_conn(srv, master_conn);
        return false;
    }
    conn_flush(srv, master_conn);
    return !master_conn->closed;
}

[[nodiscard]] static bool is_self_target_host(const kv_server_t* srv, const char* host, uint16_t port)
{
    if (srv->port == 0U || port != srv->port)
    {
        return false;
    }
    if (strcmp(host, "127.0.0.1") == 0 || strcmp(host, "localhost") == 0
        || strcmp(host, "::1") == 0 || strcmp(host, "0.0.0.0") == 0
        || strcmp(host, "::") == 0
        || (srv->bind_addr[0] != '\0' && strcmp(host, srv->bind_addr) == 0))
    {
        return true;
    }
    return false;
}

[[nodiscard]] static bool sockaddr_is_self(const kv_server_t* srv, const struct sockaddr* sa, uint16_t port)
{
    if (srv->port == 0U || port != srv->port || sa == nullptr)
    {
        return false;
    }
    if (sa->sa_family == AF_INET)
    {
        auto sin = (const struct sockaddr_in*)sa;
        auto haddr = ntohl(sin->sin_addr.s_addr);
        if ((haddr >> 24) == 127U || haddr == INADDR_ANY)
        {
            return true;
        }
    }
    else if (sa->sa_family == AF_INET6)
    {
        auto sin6 = (const struct sockaddr_in6*)sa;
        if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr) || IN6_IS_ADDR_UNSPECIFIED(&sin6->sin6_addr))
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]] static enum KvStatus connect_to_master(
    kv_server_t* srv,
    const char* host,
    uint16_t port
)
{
    if (is_self_target_host(srv, host, port))
    {
        return KV_ERR_INVALID;
    }

    char port_str[16] = {};
    (void)snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    // Fast path for numeric IP literals avoids DNS lookup completely; non-numeric hostnames
    // fall back to synchronous getaddrinfo() (keep master_host as an IP to avoid DNS stalls).
    struct addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST;

    struct addrinfo* res = nullptr;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || res == nullptr)
    {
        hints.ai_flags = 0;
        if (getaddrinfo(host, port_str, &hints, &res) != 0 || res == nullptr)
        {
            return KV_ERR_IO;
        }
    }

    int mfd = -1;
    bool pending = false;
    bool self_match = false;
    for (auto rp = res; rp != nullptr; rp = rp->ai_next)
    {
        if (sockaddr_is_self(srv, rp->ai_addr, port))
        {
            self_match = true;
            continue;
        }
        mfd = socket(rp->ai_family, rp->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, rp->ai_protocol);
        if (mfd < 0)
        {
            continue;
        }
        int one = 1;
        (void)setsockopt(mfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        auto rc = connect(mfd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0)
        {
            pending = false;
            break;
        }
        if (errno == EINPROGRESS)
        {
            pending = true;
            break;
        }
        close(mfd);
        mfd = -1;
    }
    freeaddrinfo(res);

    if (mfd < 0)
    {
        return self_match ? KV_ERR_INVALID : KV_ERR_IO;
    }

    auto conn = conn_create(KV_CONN_MASTER_UPSTREAM, mfd);
    if (conn == nullptr)
    {
        close(mfd);
        return KV_ERR_OOM;
    }
    conn->connect_pending = pending;
    conn->epoll_out_armed = pending;

    struct epoll_event ev = {};
    ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP | (pending ? EPOLLOUT : 0U);
    ev.data.ptr = conn;
    if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, mfd, &ev) < 0)
    {
        close(mfd);
        free(conn);
        return KV_ERR_IO;
    }

    if (!pending)
    {
        if (!queue_sync_handshake(srv, conn))
        {
            return KV_ERR_IO;
        }
    }

    if (srv->master_conn != nullptr)
    {
        srv_close_conn(srv, srv->master_conn);
    }
    srv->master_conn = conn;
    srv->master_handshake_done = false;
    srv->reconnect_at_ms = 0;
    return KV_OK;
}

enum KvStatus kv_server_set_replicaof(kv_server_t* srv, const char* host, uint16_t port)
{
    if (srv == nullptr || host == nullptr || host[0] == '\0' || port == 0U)
    {
        return KV_ERR_INVALID;
    }

    auto hlen = strlen(host);
    if (hlen >= KV_MAX_HOST_LEN)
    {
        return KV_ERR_INVALID;
    }

    if (is_self_target_host(srv, host, port))
    {
        return KV_ERR_INVALID;
    }

    if (srv->epoll_fd < 0)
    {
        memcpy(srv->master_host, host, hlen + 1U);
        srv->master_port = port;
        srv->role = KV_ROLE_REPLICA;
        srv->master_handshake_done = false;
        srv->reconnect_at_ms = 0;
        srv->reconnect_backoff_ms = 0U;
        return KV_OK;
    }

    auto rc = connect_to_master(srv, host, port);
    if (rc != KV_OK)
    {
        return rc;
    }

    memcpy(srv->master_host, host, hlen + 1U);
    srv->master_port = port;
    srv->role = KV_ROLE_REPLICA;
    srv->reconnect_backoff_ms = 0U;
    srv->reconnect_at_ms = 0;
    return KV_OK;
}

void kv_server_clear_replicaof(kv_server_t* srv)
{
    if (srv == nullptr)
    {
        return;
    }
    srv->role = KV_ROLE_MASTER;
    srv->master_host[0] = '\0';
    srv->master_port = 0U;
    srv->master_handshake_done = false;
    srv->reconnect_at_ms = 0;
    srv->reconnect_backoff_ms = 0U;
    if (srv->master_conn != nullptr)
    {
        srv_close_conn(srv, srv->master_conn);
    }
}

enum KvStatus kv_server_init_headless(
    kv_server_t* srv,
    const char* wal_path,
    enum KvFsyncPolicy policy
)
{
    if (srv == nullptr)
    {
        return KV_ERR_INVALID;
    }
    *srv = (kv_server_t)
    {
    };
    srv->epoll_fd = -1;
    srv->listen_fd = -1;
    srv->timer_fd = -1;
    srv->role = KV_ROLE_MASTER;
    srv->start_mono_ms = kv_monotonic_ms();

    auto rc = kv_dict_init(&srv->dict);
    if (rc != KV_OK)
    {
        return rc;
    }
    rc = kv_wal_open(&srv->wal, wal_path, policy);
    if (rc != KV_OK)
    {
        kv_dict_destroy(&srv->dict);
        return rc;
    }
    rc = kv_wal_replay(&srv->wal, &srv->dict);
    if (rc != KV_OK)
    {
        kv_wal_close(&srv->wal);
        kv_dict_destroy(&srv->dict);
        return rc;
    }
    return KV_OK;
}

enum KvStatus kv_server_init(kv_server_t* srv, const kv_server_config_t* cfg)
{
    if (srv == nullptr || cfg == nullptr)
    {
        return KV_ERR_INVALID;
    }

    auto rc = kv_server_init_headless(srv, cfg->wal_path, cfg->fsync_policy);
    if (rc != KV_OK)
    {
        return rc;
    }
    srv->port = cfg->port;
    const char* bind_str = (cfg->bind_addr != nullptr && cfg->bind_addr[0] != '\0')
                               ? cfg->bind_addr
                               : "0.0.0.0";
    auto blen = strlen(bind_str);
    if (blen >= sizeof(srv->bind_addr))
    {
        kv_server_destroy(srv);
        return KV_ERR_INVALID;
    }
    memcpy(srv->bind_addr, bind_str, blen + 1U);

    srv->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (srv->epoll_fd < 0)
    {
        kv_server_destroy(srv);
        return KV_ERR_IO;
    }

    srv->listen_fd = create_listen_socket(srv->bind_addr, srv->port);
    if (srv->listen_fd < 0)
    {
        kv_server_destroy(srv);
        return KV_ERR_IO;
    }

    struct sockaddr_storage ss = {};
    socklen_t ss_len = sizeof(ss);
    if (getsockname(srv->listen_fd, (struct sockaddr*)&ss, &ss_len) == 0)
    {
        if (ss.ss_family == AF_INET)
        {
            srv->port = ntohs(((const struct sockaddr_in*)&ss)->sin_port);
        }
        else if (ss.ss_family == AF_INET6)
        {
            srv->port = ntohs(((const struct sockaddr_in6*)&ss)->sin6_port);
        }
    }

    srv->timer_fd = create_tick_timerfd(KV_TIMER_TICK_MS);
    if (srv->timer_fd < 0)
    {
        kv_server_destroy(srv);
        return KV_ERR_IO;
    }

    srv->listen_conn = conn_create(KV_CONN_LISTENER, srv->listen_fd);
    srv->timer_conn = conn_create(KV_CONN_TIMER, srv->timer_fd);
    if (srv->listen_conn == nullptr || srv->timer_conn == nullptr)
    {
        kv_server_destroy(srv);
        return KV_ERR_OOM;
    }

    struct epoll_event ev_listen = {};
    ev_listen.events = EPOLLIN | EPOLLET;
    ev_listen.data.ptr = srv->listen_conn;
    if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, srv->listen_fd, &ev_listen) < 0)
    {
        kv_server_destroy(srv);
        return KV_ERR_IO;
    }

    struct epoll_event ev_timer = {};
    ev_timer.events = EPOLLIN | EPOLLET;
    ev_timer.data.ptr = srv->timer_conn;
    if (epoll_ctl(srv->epoll_fd, EPOLL_CTL_ADD, srv->timer_fd, &ev_timer) < 0)
    {
        kv_server_destroy(srv);
        return KV_ERR_IO;
    }

    if (cfg->replicaof_host != nullptr && cfg->replicaof_host[0] != '\0' && cfg->replicaof_port > 0U)
    {
        auto rep_rc = kv_server_set_replicaof(srv, cfg->replicaof_host, cfg->replicaof_port);
        if (rep_rc != KV_OK)
        {
            kv_server_destroy(srv);
            return rep_rc;
        }
    }

    return KV_OK;
}

enum KvStatus kv_server_run(kv_server_t* srv)
{
    if (srv == nullptr || srv->epoll_fd < 0)
    {
        return KV_ERR_INVALID;
    }

    struct sigaction sa_ign = {};
    sa_ign.sa_handler = SIG_IGN;
    (void)sigemptyset(&sa_ign.sa_mask);
    (void)sigaction(SIGPIPE, &sa_ign, nullptr);

    g_kv_signal_stop = 0;
    struct sigaction sa_stop = {};
    sa_stop.sa_handler = kv_on_signal;
    (void)sigemptyset(&sa_stop.sa_mask);
    (void)sigaction(SIGINT, &sa_stop, nullptr);
    (void)sigaction(SIGTERM, &sa_stop, nullptr);

    srv->running = true;
    struct epoll_event events[KV_SRV_MAX_EVENTS] = {};

    while (srv->running && g_kv_signal_stop == 0)
    {
        auto nfds = epoll_wait(srv->epoll_fd, events, KV_SRV_MAX_EVENTS, -1);
        if (nfds < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }

        for (int i = 0; i < nfds; ++i)
        {
            auto conn = (kv_conn_t*)events[i].data.ptr;
            auto mask = events[i].events;
            if (conn == nullptr || conn->closed)
            {
                continue;
            }

            switch (conn->kind)
            {
            case KV_CONN_LISTENER:
                handle_accept(srv);
                break;

            case KV_CONN_TIMER:
                handle_timer(srv);
                break;

            case KV_CONN_CLIENT:
                if ((mask & EPOLLERR) != 0U)
                {
                    srv_close_conn(srv, conn);
                    break;
                }
                if ((mask & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)) != 0U)
                {
                    handle_client_read(srv, conn);
                }
                if (!conn->closed && (mask & EPOLLOUT) != 0U)
                {
                    conn_flush(srv, conn);
                }
                if (!conn->closed && (mask & EPOLLHUP) != 0U && kv_buf_len(&conn->out_buf) == 0U)
                {
                    srv_close_conn(srv, conn);
                }
                break;

            case KV_CONN_MASTER_UPSTREAM:
                if ((mask & EPOLLERR) != 0U)
                {
                    srv_close_conn(srv, conn);
                    srv_schedule_master_reconnect(srv);
                    break;
                }
                if (conn->connect_pending && (mask & EPOLLOUT) != 0U)
                {
                    int so_err = 0;
                    socklen_t err_len = sizeof(so_err);
                    if (getsockopt(conn->fd, SOL_SOCKET, SO_ERROR, &so_err, &err_len) < 0
                        || so_err != 0)
                    {
                        srv_close_conn(srv, conn);
                        srv_schedule_master_reconnect(srv);
                        break;
                    }
                    conn->connect_pending = false;
                    conn_update_epoll_out(srv, conn, false);
                    if (!queue_sync_handshake(srv, conn))
                    {
                        srv_schedule_master_reconnect(srv);
                        break;
                    }
                }
                if (!conn->closed && (mask & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)) != 0U)
                {
                    handle_master_read(srv, conn);
                }
                if (!conn->closed && !conn->connect_pending && (mask & EPOLLOUT) != 0U)
                {
                    conn_flush(srv, conn);
                }
                if (!conn->closed && (mask & EPOLLHUP) != 0U)
                {
                    srv_close_conn(srv, conn);
                    srv_schedule_master_reconnect(srv);
                }
                break;
            }
        }

        srv_reap_closed(srv);
    }

    srv->running = false;
    (void)kv_wal_sync(&srv->wal);
    return KV_OK;
}

void kv_server_stop(kv_server_t* srv)
{
    if (srv != nullptr)
    {
        srv->running = false;
    }
}

void kv_server_destroy(kv_server_t* srv)
{
    if (srv == nullptr)
    {
        return;
    }

    while (srv->clients_head != nullptr)
    {
        srv_close_conn(srv, srv->clients_head);
    }
    if (srv->master_conn != nullptr)
    {
        srv_close_conn(srv, srv->master_conn);
    }
    srv_reap_closed(srv);

    if (srv->listen_conn != nullptr)
    {
        kv_buf_free(&srv->listen_conn->in_buf);
        kv_buf_free(&srv->listen_conn->out_buf);
        free(srv->listen_conn);
        srv->listen_conn = nullptr;
    }
    if (srv->timer_conn != nullptr)
    {
        kv_buf_free(&srv->timer_conn->in_buf);
        kv_buf_free(&srv->timer_conn->out_buf);
        free(srv->timer_conn);
        srv->timer_conn = nullptr;
    }

    if (srv->timer_fd >= 0)
    {
        close(srv->timer_fd);
        srv->timer_fd = -1;
    }
    if (srv->listen_fd >= 0)
    {
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    if (srv->epoll_fd >= 0)
    {
        close(srv->epoll_fd);
        srv->epoll_fd = -1;
    }

    kv_wal_close(&srv->wal);
    kv_dict_destroy(&srv->dict);
}
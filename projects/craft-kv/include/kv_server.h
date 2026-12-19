#ifndef CRAFT_KV_SERVER_H
#define CRAFT_KV_SERVER_H

#include "kv_dict.h"
#include "kv_resp.h"
#include "kv_wal.h"

static constexpr size_t KV_MAX_HOST_LEN = 256U;

typedef struct kv_conn kv_conn_t;

typedef struct kv_server_config
{
    const char* bind_addr;
    uint16_t port;
    const char* wal_path;
    enum KvFsyncPolicy fsync_policy;
    const char* replicaof_host;
    uint16_t replicaof_port;
} kv_server_config_t;

typedef struct kv_server
{
    kv_dict_t dict;
    kv_wal_t wal;
    int epoll_fd;
    int listen_fd;
    int timer_fd;
    uint16_t port;
    char bind_addr[KV_MAX_HOST_LEN];
    enum KvRole role;
    char master_host[KV_MAX_HOST_LEN];
    uint16_t master_port;
    bool master_handshake_done;
    int64_t reconnect_at_ms;
    uint32_t reconnect_backoff_ms;
    bool accept_paused;
    kv_conn_t* listen_conn;
    kv_conn_t* timer_conn;
    kv_conn_t* master_conn;
    kv_conn_t* clients_head;
    kv_conn_t* closing_head;
    size_t client_count;
    size_t replica_count;
    uint64_t commands_processed;
    int64_t start_mono_ms;
    bool running;
} kv_server_t;

[[nodiscard]] enum KvStatus kv_server_init(kv_server_t* srv, const kv_server_config_t* cfg);
[[nodiscard]] enum KvStatus kv_server_init_headless(
    kv_server_t* srv,
    const char* wal_path,
    enum KvFsyncPolicy policy
);
[[nodiscard]] enum KvStatus kv_server_run(kv_server_t* srv);
void kv_server_stop(kv_server_t* srv);
void kv_server_destroy(kv_server_t* srv);

[[nodiscard]] enum KvStatus kv_server_set_replicaof(
    kv_server_t* srv,
    const char* host,
    uint16_t port
);
void kv_server_clear_replicaof(kv_server_t* srv);

[[nodiscard]] enum KvStatus kv_server_encode_set_command(
    kv_buf_t* wire,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms
);

void kv_server_exec_command(
    kv_server_t* srv,
    const kv_slice_t* argv,
    size_t argc,
    bool from_master,
    kv_buf_t* out
);

#endif // CRAFT_KV_SERVER_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kv_server.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_usage(const char* prog)
{
    printf(
        "Usage: %s [options]\n"
        "\n"
        "Options:\n"
        "  --bind <ip>             Bind IPv4 address (default: 0.0.0.0)\n"
        "  --port <port>           TCP listening port (default: 6379)\n"
        "  --wal <path>            WAL file path (default: craft-kv.wal; empty disables WAL)\n"
        "  --no-wal                Disable WAL persistence (pure in-memory)\n"
        "  --fsync <policy>        WAL fsync policy: always | everysec | no (default: everysec)\n"
        "  --replicaof <host:port> Start as read-only replica of upstream master\n"
        "  -h, --help              Show this help message\n",
        prog
    );
}

[[nodiscard]] static bool parse_port(const char* str, uint16_t* out_port)
{
    if (str == nullptr || str[0] == '\0' || out_port == nullptr)
    {
        return false;
    }
    unsigned long val = 0UL;
    for (size_t i = 0; str[i] != '\0'; ++i)
    {
        if (str[i] < '0' || str[i] > '9')
        {
            return false;
        }
        val = val * 10UL + (unsigned long)(str[i] - '0');
        if (val > 65'535UL)
        {
            return false;
        }
    }
    if (val == 0UL)
    {
        return false;
    }
    *out_port = (uint16_t)val;
    return true;
}

[[nodiscard]] static bool parse_fsync_policy(const char* str, enum KvFsyncPolicy* out_policy)
{
    if (str == nullptr || out_policy == nullptr)
    {
        return false;
    }
    if (strcmp(str, "always") == 0)
    {
        *out_policy = KV_FSYNC_ALWAYS;
        return true;
    }
    if (strcmp(str, "everysec") == 0)
    {
        *out_policy = KV_FSYNC_EVERYSEC;
        return true;
    }
    if (strcmp(str, "no") == 0)
    {
        *out_policy = KV_FSYNC_NO;
        return true;
    }
    return false;
}

[[nodiscard]] static const char* fsync_policy_name(enum KvFsyncPolicy policy)
{
    switch (policy)
    {
    case KV_FSYNC_ALWAYS:
        return "always";
    case KV_FSYNC_EVERYSEC:
        return "everysec";
    case KV_FSYNC_NO:
        return "no";
    }
    return "unknown";
}

int main(int argc, char** argv)
{
    kv_server_config_t cfg = {
        .bind_addr = "0.0.0.0",
        .port = KV_DEFAULT_PORT,
        .wal_path = "craft-kv.wal",
        .fsync_policy = KV_FSYNC_EVERYSEC,
        .replicaof_host = nullptr,
        .replicaof_port = 0U,
    };

    char replica_host_buf[KV_MAX_HOST_LEN] = {};

    for (int i = 1; i < argc; ++i)
    {
        auto arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0)
        {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        }
        if (strcmp(arg, "--no-wal") == 0)
        {
            cfg.wal_path = nullptr;
            continue;
        }
        if (strcmp(arg, "--bind") == 0 && i + 1 < argc)
        {
            cfg.bind_addr = argv[++i];
            continue;
        }
        if (strcmp(arg, "--port") == 0 && i + 1 < argc)
        {
            if (!parse_port(argv[++i], &cfg.port))
            {
                fprintf(stderr, "Error: invalid --port value\n");
                return EXIT_FAILURE;
            }
            continue;
        }
        if (strcmp(arg, "--wal") == 0 && i + 1 < argc)
        {
            auto path = argv[++i];
            cfg.wal_path = path[0] == '\0' ? nullptr : path;
            continue;
        }
        if (strcmp(arg, "--fsync") == 0 && i + 1 < argc)
        {
            if (!parse_fsync_policy(argv[++i], &cfg.fsync_policy))
            {
                fprintf(stderr, "Error: invalid --fsync value (expected always|everysec|no)\n");
                return EXIT_FAILURE;
            }
            continue;
        }
        if (strcmp(arg, "--replicaof") == 0 && i + 1 < argc)
        {
            const char* spec = argv[++i];
            const char* host_start = spec;
            size_t hlen = 0U;
            const char* port_str = nullptr;
            if (spec[0] == '[')
            {
                const char* close_br = strchr(spec + 1, ']');
                if (close_br == nullptr || close_br == spec + 1 || close_br[1] != ':')
                {
                    fprintf(stderr, "Error: --replicaof expects <host:port> or <[ipv6]:port>\n");
                    return EXIT_FAILURE;
                }
                host_start = spec + 1;
                hlen = (size_t)(close_br - host_start);
                port_str = close_br + 2;
            }
            else
            {
                const char* colon = strrchr(spec, ':');
                if (colon == nullptr || colon == spec || strchr(spec, ':') != colon)
                {
                    fprintf(stderr, "Error: --replicaof expects <host:port> or <[ipv6]:port>\n");
                    return EXIT_FAILURE;
                }
                hlen = (size_t)(colon - spec);
                port_str = colon + 1;
            }
            if (hlen >= sizeof(replica_host_buf))
            {
                fprintf(stderr, "Error: master hostname too long\n");
                return EXIT_FAILURE;
            }
            memcpy(replica_host_buf, host_start, hlen);
            replica_host_buf[hlen] = '\0';
            uint16_t mport = 0U;
            if (!parse_port(port_str, &mport))
            {
                fprintf(stderr, "Error: invalid master port in --replicaof\n");
                return EXIT_FAILURE;
            }
            cfg.replicaof_host = replica_host_buf;
            cfg.replicaof_port = mport;
            continue;
        }

        fprintf(stderr, "Error: unknown or incomplete option '%s'\n", arg);
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    kv_server_t srv = {};
    auto rc = kv_server_init(&srv, &cfg);
    if (rc != KV_OK)
    {
        fprintf(stderr, "Failed to initialize craft-kv-server: %s\n", kv_status_str(rc));
        return EXIT_FAILURE;
    }

    printf(
        "craft-kv-server v1.0.0 listening on %s:%u (role=%s, wal=%s, fsync=%s)\n",
        cfg.bind_addr,
        (unsigned)srv.port,
        srv.role == KV_ROLE_MASTER ? "master" : "replica",
        cfg.wal_path != nullptr ? cfg.wal_path : "disabled",
        fsync_policy_name(cfg.fsync_policy)
    );
    if (cfg.wal_path != nullptr)
    {
        printf(
            "WAL replay complete: %" PRIu64 " records applied, %zu live keys%s\n",
            srv.wal.replayed_records,
            kv_dict_count(&srv.dict),
            srv.wal.truncated_tail ? " (truncated corrupt tail record)" : ""
        );
    }
    if (srv.role == KV_ROLE_REPLICA)
    {
        printf("Replicating from upstream master %s:%u\n", srv.master_host, (unsigned)srv.master_port);
    }
    fflush(stdout);

    auto run_rc = kv_server_run(&srv);
    printf("\nShutting down craft-kv-server cleanly (flushing WAL)...\n");
    kv_server_destroy(&srv);
    return run_rc == KV_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
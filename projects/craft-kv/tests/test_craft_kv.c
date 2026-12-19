#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kv_common.h"
#include "kv_dict.h"
#include "kv_resp.h"
#include "kv_server.h"
#include "kv_wal.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

constexpr size_t KV_TEST_REHASH_KEYS = 5'000U;
constexpr size_t KV_TEST_UPDATE_KEYS = 1'000U;
constexpr size_t KV_TEST_DELETE_KEYS = 2'500U;
constexpr size_t KV_TEST_EXPIRE_KEYS = 200U;
constexpr size_t KV_TEST_LIVE_KEYS = 50U;

static int g_test_failures = 0;

static void check_true(bool cond, const char* msg, int line)
{
    if (!cond)
    {
        fprintf(stderr, "  [FAIL] line %d: %s\n", line, msg);
        g_test_failures++;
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

static bool count_iter_cb(
    const char*,
    size_t,
    const char*,
    size_t,
    int64_t,
    void* ctx
)
{
    auto counter = (size_t*)ctx;
    (*counter)++;
    return true;
}

static void test_crc32_known_vector()
{
    printf("[TEST] CRC32 known IEEE 802.3 vector...\n");
    constexpr char SAMPLE[] = "123456789";
    auto crc = kv_crc32((const uint8_t*)SAMPLE, sizeof(SAMPLE) - 1U);
    check_true(crc == 0xCBF4'3926U, "CRC32('123456789') == 0xCBF43926", __LINE__);
    check_true(kv_crc32(nullptr, 0U) == 0U, "CRC32(empty) == 0", __LINE__);
}

static void test_dict_basic_and_binary_safety()
{
    printf("[TEST] Dict basic ops & binary-safe keys/values...\n");
    kv_dict_t dict = {};
    check_true(kv_dict_init(&dict) == KV_OK, "kv_dict_init", __LINE__);

    constexpr char BIN_KEY[] = {'k', '\0', 'e', 'y', '\x01'};
    constexpr char BIN_VAL[] = {'v', '\0', 'a', '\r', '\n', 'l'};
    check_true(
        kv_dict_set(&dict, BIN_KEY, sizeof(BIN_KEY), BIN_VAL, sizeof(BIN_VAL), KV_NO_EXPIRE)
        == KV_OK,
        "set binary key/val",
        __LINE__
    );

    kv_slice_t out = {};
    check_true(
        kv_dict_get(&dict, BIN_KEY, sizeof(BIN_KEY), &out) == KV_OK,
        "get binary key",
        __LINE__
    );
    check_true(
        out.len == sizeof(BIN_VAL) && memcmp(out.data, BIN_VAL, sizeof(BIN_VAL)) == 0,
        "binary value matches byte-for-byte",
        __LINE__
    );

    // Overwrite existing key
    check_true(
        kv_dict_set(&dict, BIN_KEY, sizeof(BIN_KEY), "updated", 7U, KV_NO_EXPIRE) == KV_OK,
        "overwrite binary key",
        __LINE__
    );
    check_true(
        kv_dict_get(&dict, BIN_KEY, sizeof(BIN_KEY), &out) == KV_OK
        && out.len == 7U && memcmp(out.data, "updated", 7U) == 0,
        "updated value matches",
        __LINE__
    );
    check_true(kv_dict_count(&dict) == 1U, "count remains 1 after overwrite", __LINE__);

    // Delete and re-check
    check_true(kv_dict_del(&dict, BIN_KEY, sizeof(BIN_KEY)), "del existing key", __LINE__);
    check_true(!kv_dict_del(&dict, BIN_KEY, sizeof(BIN_KEY)), "del missing key returns false", __LINE__);
    check_true(!kv_dict_exists(&dict, BIN_KEY, sizeof(BIN_KEY)), "exists returns false", __LINE__);

    kv_dict_destroy(&dict);
}

static void test_dict_progressive_rehash_5000()
{
    printf("[TEST] Dict progressive rehashing across 5'000 keys...\n");
    kv_dict_t dict = {};
    check_true(kv_dict_init(&dict) == KV_OK, "dict init", __LINE__);

    bool saw_rehashing = false;
    char key[64] = {};
    char val[64] = {};

    for (size_t i = 0; i < KV_TEST_REHASH_KEYS; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "rehash:key:%zu", i);
        auto vlen = (size_t)snprintf(val, sizeof(val), "val:%zu:payload", i);
        check_true(
            kv_dict_set(&dict, key, klen, val, vlen, KV_NO_EXPIRE) == KV_OK,
            "insert during progressive rehash",
            __LINE__
        );
        if (kv_dict_is_rehashing(&dict))
        {
            saw_rehashing = true;
        }
    }
    check_true(saw_rehashing, "progressive rehashing activated", __LINE__);
    check_true(kv_dict_count(&dict) == KV_TEST_REHASH_KEYS, "count == 5000", __LINE__);

    // Verify all 5'000 keys
    for (size_t i = 0; i < KV_TEST_REHASH_KEYS; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "rehash:key:%zu", i);
        auto vlen = (size_t)snprintf(val, sizeof(val), "val:%zu:payload", i);
        kv_slice_t got = {};
        auto rc = kv_dict_get(&dict, key, klen, &got);
        if (rc != KV_OK || got.len != vlen || memcmp(got.data, val, vlen) != 0)
        {
            check_true(false, "verify 5000 key match", __LINE__);
            break;
        }
    }

    // Overwrite 1'000 keys
    for (size_t i = 0; i < KV_TEST_UPDATE_KEYS; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "rehash:key:%zu", i);
        auto vlen = (size_t)snprintf(val, sizeof(val), "newval:%zu", i);
        check_true(
            kv_dict_set(&dict, key, klen, val, vlen, KV_NO_EXPIRE) == KV_OK,
            "update key",
            __LINE__
        );
    }
    check_true(kv_dict_count(&dict) == KV_TEST_REHASH_KEYS, "count still 5000", __LINE__);

    // Delete 2'500 keys (indices 2500..4999)
    for (size_t i = KV_TEST_DELETE_KEYS; i < KV_TEST_REHASH_KEYS; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "rehash:key:%zu", i);
        if (!kv_dict_del(&dict, key, klen))
        {
            check_true(false, "delete key in second half", __LINE__);
            break;
        }
    }

    auto expected_remaining = KV_TEST_REHASH_KEYS - KV_TEST_DELETE_KEYS;
    check_true(kv_dict_count(&dict) == expected_remaining, "remaining count == 2500", __LINE__);

    size_t visited = 0U;
    check_true(kv_dict_foreach(&dict, count_iter_cb, &visited), "foreach succeeds", __LINE__);
    check_true(visited == expected_remaining, "foreach visited exact 2500 keys", __LINE__);

    // Verify updated values in 0..999 and original values in 1000..2499
    for (size_t i = 0; i < expected_remaining; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "rehash:key:%zu", i);
        size_t vlen = 0U;
        if (i < KV_TEST_UPDATE_KEYS)
        {
            vlen = (size_t)snprintf(val, sizeof(val), "newval:%zu", i);
        }
        else
        {
            vlen = (size_t)snprintf(val, sizeof(val), "val:%zu:payload", i);
        }
        kv_slice_t got = {};
        if (kv_dict_get(&dict, key, klen, &got) != KV_OK || got.len != vlen
            || memcmp(got.data, val, vlen) != 0)
        {
            check_true(false, "surviving key value mismatch", __LINE__);
            break;
        }
    }

    kv_dict_destroy(&dict);
}

static void test_dict_ttl_lazy_and_active()
{
    printf("[TEST] Dict lazy & active TTL expiration...\n");
    kv_dict_t dict = {};
    check_true(kv_dict_init(&dict) == KV_OK, "dict init", __LINE__);

    auto now = kv_now_ms();
    check_true(
        kv_dict_set(&dict, "ephemeral", 9U, "temp", 4U, now + 50) == KV_OK,
        "set ephemeral key with 50ms TTL",
        __LINE__
    );
    check_true(
        kv_dict_set(&dict, "forever", 7U, "stay", 4U, KV_NO_EXPIRE) == KV_OK,
        "set persistent key",
        __LINE__
    );

    check_true(kv_dict_ttl_ms(&dict, "ephemeral", 9U) > 0, "ephemeral TTL > 0", __LINE__);
    check_true(kv_dict_ttl_ms(&dict, "forever", 7U) == -1, "persistent TTL == -1", __LINE__);
    check_true(kv_dict_ttl_ms(&dict, "missing", 7U) == -2, "missing TTL == -2", __LINE__);

    // Wait for lazy expiration
    sleep_ms(75);
    kv_slice_t out = {};
    check_true(
        kv_dict_get(&dict, "ephemeral", 9U, &out) == KV_ERR_NOT_FOUND,
        "lazy expiration hides expired key on GET",
        __LINE__
    );
    check_true(!kv_dict_exists(&dict, "ephemeral", 9U), "expired key does not exist", __LINE__);
    check_true(kv_dict_ttl_ms(&dict, "ephemeral", 9U) == -2, "expired key TTL == -2", __LINE__);
    check_true(kv_dict_exists(&dict, "forever", 7U), "persistent key survives", __LINE__);

    // Active expiration sampling test
    kv_dict_destroy(&dict);
    check_true(kv_dict_init(&dict) == KV_OK, "re-init dict for active expire", __LINE__);

    auto past = kv_now_ms() - 10;
    char key[64] = {};
    for (size_t i = 0; i < KV_TEST_EXPIRE_KEYS; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "stale:%zu", i);
        check_true(kv_dict_set(&dict, key, klen, "x", 1U, past) == KV_OK, "insert stale", __LINE__);
    }
    for (size_t i = 0; i < KV_TEST_LIVE_KEYS; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "live:%zu", i);
        check_true(
            kv_dict_set(&dict, key, klen, "ok", 2U, KV_NO_EXPIRE) == KV_OK,
            "insert live",
            __LINE__
        );
    }

    size_t total_swept = 0U;
    for (size_t cycle = 0; cycle < 80U && kv_dict_count(&dict) > KV_TEST_LIVE_KEYS; ++cycle)
    {
        total_swept += kv_dict_active_expire_cycle(&dict, KV_ACTIVE_EXPIRE_SAMPLES);
    }
    check_true(total_swept > 0U, "active expire cycle reclaimed stale keys", __LINE__);
    check_true(
        kv_dict_count(&dict) <= KV_TEST_LIVE_KEYS + 10U,
        "active expire cycle cleared vast majority of stale keys",
        __LINE__
    );

    for (size_t i = 0; i < KV_TEST_LIVE_KEYS; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "live:%zu", i);
        check_true(kv_dict_exists(&dict, key, klen), "live key preserved after active sweep", __LINE__);
    }

    kv_dict_destroy(&dict);
}

static void test_wal_replay_torn_tail_and_compact()
{
    printf("[TEST] WAL persistence, replay, torn-tail recovery & atomic compaction...\n");
    char wal_path[128] = {};
    (void)snprintf(wal_path, sizeof(wal_path), "/tmp/craft_kv_test_%ld.wal", (long)getpid());
    (void)unlink(wal_path);

    kv_wal_t wal = {};
    check_true(kv_wal_open(&wal, wal_path, KV_FSYNC_ALWAYS) == KV_OK, "wal open", __LINE__);

    char key[64] = {};
    char val[64] = {};
    for (size_t i = 0; i < 150U; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "wal:k:%zu", i);
        auto vlen = (size_t)snprintf(val, sizeof(val), "v1:%zu", i);
        check_true(
            kv_wal_append_set(&wal, key, klen, val, vlen, KV_NO_EXPIRE) == KV_OK,
            "wal append initial set",
            __LINE__
        );
    }
    for (size_t i = 0; i < 50U; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "wal:k:%zu", i);
        auto vlen = (size_t)snprintf(val, sizeof(val), "v2:%zu", i);
        check_true(
            kv_wal_append_set(&wal, key, klen, val, vlen, KV_NO_EXPIRE) == KV_OK,
            "wal append overwrite",
            __LINE__
        );
    }
    for (size_t i = 110U; i < 150U; ++i)
    {
        auto klen = (size_t)snprintf(key, sizeof(key), "wal:k:%zu", i);
        check_true(kv_wal_append_del(&wal, key, klen) == KV_OK, "wal append del", __LINE__);
    }

    // Add one already-expired key and one future-TTL key
    auto now = kv_now_ms();
    check_true(
        kv_wal_append_set(&wal, "wal:expired", 11U, "gone", 4U, now - 5'000) == KV_OK,
        "wal append expired key",
        __LINE__
    );
    check_true(
        kv_wal_append_set(&wal, "wal:future", 10U, "alive", 5U, now + 60'000) == KV_OK,
        "wal append future TTL key",
        __LINE__
    );
    kv_wal_close(&wal);

    // Simulate power-loss torn tail by appending 9 incomplete garbage bytes
    auto raw_fd = open(wal_path, O_WRONLY | O_APPEND | O_CLOEXEC);
    check_true(raw_fd >= 0, "open wal for torn-tail injection", __LINE__);
    if (raw_fd >= 0)
    {
        constexpr uint8_t GARBAGE[9] = {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x99, 0x00, 0x00, 0x42};
        check_true(write(raw_fd, GARBAGE, sizeof(GARBAGE)) == (ssize_t)sizeof(GARBAGE),
                   "inject torn tail bytes",
                   __LINE__
        );
        close(raw_fd);
    }

    // Replay into fresh dict and verify torn tail recovery
    kv_dict_t dict = {};
    check_true(kv_dict_init(&dict) == KV_OK, "dict init for replay", __LINE__);
    check_true(kv_wal_open(&wal, wal_path, KV_FSYNC_EVERYSEC) == KV_OK, "reopen wal", __LINE__);
    check_true(kv_wal_replay(&wal, &dict) == KV_OK, "replay wal with torn tail", __LINE__);
    check_true(wal.truncated_tail, "torn tail detected & truncated", __LINE__);
    check_true(kv_dict_count(&dict) == 111U, "110 persistent + 1 future TTL key restored", __LINE__);
    check_true(!kv_dict_exists(&dict, "wal:expired", 11U), "expired WAL record skipped", __LINE__);
    check_true(kv_dict_ttl_ms(&dict, "wal:future", 10U) > 0, "future TTL preserved", __LINE__);

    kv_slice_t got = {};
    check_true(
        kv_dict_get(&dict, "wal:k:10", 8U, &got) == KV_OK
        && got.len == 5U && memcmp(got.data, "v2:10", 5U) == 0,
        "overwritten key has v2 value",
        __LINE__
    );
    check_true(!kv_dict_exists(&dict, "wal:k:120", 9U), "deleted key stays deleted", __LINE__);

    // Append after truncation to ensure file offset was healed cleanly
    check_true(
        kv_dict_set(&dict, "wal:after_heal", 14U, "ok", 2U, KV_NO_EXPIRE) == KV_OK,
        "set key after heal",
        __LINE__
    );
    check_true(
        kv_wal_append_set(&wal, "wal:after_heal", 14U, "ok", 2U, KV_NO_EXPIRE) == KV_OK,
        "append to healed wal",
        __LINE__
    );

    struct stat st_before = {};
    check_true(stat(wal_path, &st_before) == 0, "stat before compact", __LINE__);

    // Atomic compaction
    check_true(kv_wal_compact(&wal, &dict) == KV_OK, "wal compact succeeds", __LINE__);

    struct stat st_after = {};
    check_true(stat(wal_path, &st_after) == 0, "stat after compact", __LINE__);
    check_true(st_after.st_size < st_before.st_size, "compacted WAL is smaller", __LINE__);
    kv_wal_close(&wal);
    kv_dict_destroy(&dict);

    // Reopen compacted WAL and verify 100% state fidelity
    check_true(kv_dict_init(&dict) == KV_OK, "dict init after compact", __LINE__);
    check_true(kv_wal_open(&wal, wal_path, KV_FSYNC_NO) == KV_OK, "open compacted wal", __LINE__);
    check_true(kv_wal_replay(&wal, &dict) == KV_OK, "replay compacted wal", __LINE__);
    check_true(!wal.truncated_tail, "compacted wal has clean tail", __LINE__);
    check_true(kv_dict_count(&dict) == 112U, "112 keys restored from compacted wal", __LINE__);
    check_true(kv_dict_exists(&dict, "wal:after_heal", 14U), "post-heal key preserved", __LINE__);

    kv_wal_close(&wal);
    kv_dict_destroy(&dict);
    (void)unlink(wal_path);
}

static void test_resp_streaming_inline_and_format()
{
    printf("[TEST] RESP2 streaming partial frames, inline commands & reply formatting...\n");
    constexpr char FRAME[] =
        "*3\r\n$3\r\nSET\r\n$3\r\nfoo\r\n$5\r\na\0b\r\n\r\n";
    constexpr size_t FRAME_LEN = sizeof(FRAME) - 1U;

    kv_resp_cmd_t cmd = {};
    kv_resp_cmd_init(&cmd);

    // Feed 1 byte at a time
    for (size_t prefix = 1U; prefix < FRAME_LEN; ++prefix)
    {
        auto st = kv_resp_parse_command(FRAME, prefix, &cmd);
        if (st != KV_RESP_INCOMPLETE)
        {
            check_true(false, "prefix must return KV_RESP_INCOMPLETE", __LINE__);
            break;
        }
    }

    auto st = kv_resp_parse_command(FRAME, FRAME_LEN, &cmd);
    check_true(st == KV_RESP_OK, "full frame parses cleanly", __LINE__);
    check_true(cmd.argc == 3U && cmd.consumed == FRAME_LEN, "argc==3 & full consumed", __LINE__);
    check_true(cmd.argv[0].len == 3U && memcmp(cmd.argv[0].data, "SET", 3U) == 0, "arg0==SET", __LINE__);
    check_true(cmd.argv[1].len == 3U && memcmp(cmd.argv[1].data, "foo", 3U) == 0, "arg1==foo", __LINE__);
    check_true(
        cmd.argv[2].len == 5U && memcmp(cmd.argv[2].data, "a\0b\r\n", 5U) == 0,
        "binary bulk arg with NUL and CRLF matches",
        __LINE__
    );

    // Pipelined buffer with 2 commands
    constexpr char PIPE[] = "*1\r\n$4\r\nPING\r\n*2\r\n$3\r\nGET\r\n$1\r\nx\r\n";
    constexpr size_t PIPE_LEN = sizeof(PIPE) - 1U;
    check_true(kv_resp_parse_command(PIPE, PIPE_LEN, &cmd) == KV_RESP_OK, "pipeline cmd 1", __LINE__);
    check_true(cmd.argc == 1U, "pipeline cmd 1 argc==1", __LINE__);
    auto offset = cmd.consumed;
    check_true(
        kv_resp_parse_command(PIPE + offset, PIPE_LEN - offset, &cmd) == KV_RESP_OK,
        "pipeline cmd 2",
        __LINE__
    );
    check_true(cmd.argc == 2U && offset + cmd.consumed == PIPE_LEN, "pipeline cmd 2 exact", __LINE__);

    // Inline command parsing
    constexpr char INLINE_CMD[] = "SET greeting \"hello c23\"\r\n";
    check_true(
        kv_resp_parse_command(INLINE_CMD, sizeof(INLINE_CMD) - 1U, &cmd) == KV_RESP_OK,
        "inline quoted command",
        __LINE__
    );
    check_true(
        cmd.argc == 3U && cmd.argv[2].len == 9U && memcmp(cmd.argv[2].data, "hello c23", 9U) == 0,
        "inline quoted argument extracted",
        __LINE__
    );

    // Malformed frame detection
    constexpr char BAD1[] = "*notanumber\r\n";
    constexpr char BAD2[] = "SET k \"unterminated\r\n";
    check_true(
        kv_resp_parse_command(BAD1, sizeof(BAD1) - 1U, &cmd) == KV_RESP_ERROR,
        "invalid array count returns KV_RESP_ERROR",
        __LINE__
    );
    check_true(
        kv_resp_parse_command(BAD2, sizeof(BAD2) - 1U, &cmd) == KV_RESP_ERROR,
        "unterminated quote returns KV_RESP_ERROR",
        __LINE__
    );

    // Encoder + reply formatter round-trip
    kv_buf_t wire = {};
    kv_buf_t pretty = {};
    size_t consumed = 0U;

    check_true(kv_resp_write_array_header(&wire, 3U) == KV_OK, "encode array header", __LINE__);
    check_true(kv_resp_write_simple(&wire, "OK") == KV_OK, "encode simple", __LINE__);
    check_true(kv_resp_write_int(&wire, 42) == KV_OK, "encode int", __LINE__);
    check_true(kv_resp_write_null_bulk(&wire) == KV_OK, "encode null bulk", __LINE__);

    check_true(
        kv_resp_format_reply(wire.data, wire.len, &pretty, &consumed) == KV_RESP_OK
        && consumed == wire.len,
        "format array reply succeeds",
        __LINE__
    );
    check_true(
        strstr(pretty.data, "1) OK") != nullptr
        && strstr(pretty.data, "2) (integer) 42") != nullptr
        && strstr(pretty.data, "3) (nil)") != nullptr,
        "formatted array output matches expected text",
        __LINE__
    );

    kv_buf_free(&wire);
    kv_buf_free(&pretty);
    kv_resp_cmd_free(&cmd);
}

static void exec_inline_cmd(
    kv_server_t* srv,
    const char* line,
    bool from_master,
    kv_buf_t* out
)
{
    kv_buf_clear(out);
    kv_resp_cmd_t cmd = {};
    kv_resp_cmd_init(&cmd);
    auto st = kv_resp_parse_command(line, strlen(line), &cmd);
    check_true(st == KV_RESP_OK, "parse test inline command", __LINE__);
    if (st == KV_RESP_OK)
    {
        kv_server_exec_command(srv, cmd.argv, cmd.argc, from_master, out);
    }
    kv_resp_cmd_free(&cmd);
}

static void test_server_commands_and_readonly()
{
    printf("[TEST] Server command execution, INFO, BGREWRITE & replica READONLY...\n");
    char wal_path[128] = {};
    (void)snprintf(wal_path, sizeof(wal_path), "/tmp/craft_kv_srv_test_%ld.wal", (long)getpid());
    (void)unlink(wal_path);

    kv_server_t srv = {};
    check_true(
        kv_server_init_headless(&srv, wal_path, KV_FSYNC_NO) == KV_OK,
        "headless server init",
        __LINE__
    );

    kv_buf_t out = {};
    exec_inline_cmd(&srv, "PING\r\n", false, &out);
    check_true(strcmp(out.data, "+PONG\r\n") == 0, "PING -> +PONG", __LINE__);

    exec_inline_cmd(&srv, "PING hello\r\n", false, &out);
    check_true(strcmp(out.data, "$5\r\nhello\r\n") == 0, "PING hello -> $5 hello", __LINE__);

    exec_inline_cmd(&srv, "SET user:1 alice\r\n", false, &out);
    check_true(strcmp(out.data, "+OK\r\n") == 0, "SET user:1 -> +OK", __LINE__);

    exec_inline_cmd(&srv, "SET user:2 bob EX 30\r\n", false, &out);
    check_true(strcmp(out.data, "+OK\r\n") == 0, "SET with EX -> +OK", __LINE__);

    exec_inline_cmd(&srv, "GET user:1\r\n", false, &out);
    check_true(strcmp(out.data, "$5\r\nalice\r\n") == 0, "GET user:1 -> alice", __LINE__);

    exec_inline_cmd(&srv, "EXISTS user:1 missing\r\n", false, &out);
    check_true(strcmp(out.data, ":1\r\n") == 0, "EXISTS -> :1", __LINE__);

    exec_inline_cmd(&srv, "TTL user:1\r\n", false, &out);
    check_true(strcmp(out.data, ":-1\r\n") == 0, "TTL persistent -> :-1", __LINE__);

    exec_inline_cmd(&srv, "EXPIRE user:1 15\r\n", false, &out);
    check_true(strcmp(out.data, ":1\r\n") == 0, "EXPIRE -> :1", __LINE__);

    exec_inline_cmd(&srv, "DBSIZE\r\n", false, &out);
    check_true(strcmp(out.data, ":2\r\n") == 0, "DBSIZE -> :2", __LINE__);

    exec_inline_cmd(&srv, "KEYS user:*\r\n", false, &out);
    check_true(
        strncmp(out.data, "*2\r\n", 4U) == 0
        && strstr(out.data, "user:1") != nullptr
        && strstr(out.data, "user:2") != nullptr,
        "KEYS user:* returns both keys",
        __LINE__
    );

    exec_inline_cmd(&srv, "BGREWRITE\r\n", false, &out);
    check_true(strcmp(out.data, "+OK\r\n") == 0, "BGREWRITE -> +OK", __LINE__);

    exec_inline_cmd(&srv, "INFO\r\n", false, &out);
    check_true(strstr(out.data, "role:master") != nullptr, "INFO reports role:master", __LINE__);

    // Switch to read-only replica mode
    check_true(
        kv_server_set_replicaof(&srv, "127.0.0.1", 6379U) == KV_OK,
        "headless replicaof succeeds",
        __LINE__
    );
    exec_inline_cmd(&srv, "SET blocked val\r\n", false, &out);
    check_true(
        strncmp(out.data, "-READONLY", 9U) == 0,
        "client write rejected with -READONLY on replica",
        __LINE__
    );
    exec_inline_cmd(&srv, "DEL user:1\r\n", false, &out);
    check_true(
        strncmp(out.data, "-READONLY", 9U) == 0,
        "client DEL rejected with -READONLY on replica",
        __LINE__
    );

    // Master-originated replication stream write MUST succeed on replica (even with out == nullptr)
    kv_slice_t rep_args[3] = {
        {.data = "SET", .len = 3U},
        {.data = "from_master", .len = 11U},
        {.data = "synced", .len = 6U},
    };
    kv_server_exec_command(&srv, rep_args, 3U, true, nullptr);
    exec_inline_cmd(&srv, "GET from_master\r\n", false, &out);
    check_true(
        strcmp(out.data, "$6\r\nsynced\r\n") == 0,
        "replicated key readable on replica",
        __LINE__
    );

    // Promote replica back to master via REPLICAOF NO ONE
    exec_inline_cmd(&srv, "REPLICAOF NO ONE\r\n", false, &out);
    check_true(strcmp(out.data, "+OK\r\n") == 0, "REPLICAOF NO ONE -> +OK", __LINE__);
    exec_inline_cmd(&srv, "SET promoted yes\r\n", false, &out);
    check_true(strcmp(out.data, "+OK\r\n") == 0, "write succeeds after promotion", __LINE__);

    exec_inline_cmd(&srv, "DEL user:1 user:2 promoted from_master\r\n", false, &out);
    check_true(strcmp(out.data, ":4\r\n") == 0, "DEL 4 keys -> :4", __LINE__);

    exec_inline_cmd(&srv, "FOOBAR\r\n", false, &out);
    check_true(strncmp(out.data, "-ERR unknown command", 20U) == 0, "unknown command error", __LINE__);

    kv_buf_free(&out);
    kv_server_destroy(&srv);
    (void)unlink(wal_path);
}

typedef struct seen_ctx
{
    bool seen[64];
    size_t count;
    bool dup_found;
    bool invalid_key;
} seen_ctx_t;

static bool seen_iter_cb(
    const char* key,
    size_t key_len,
    const char*,
    size_t,
    int64_t,
    void* raw_ctx
)
{
    auto ctx = (seen_ctx_t*)raw_ctx;
    char buf[32] = {};
    if (key_len >= sizeof(buf))
    {
        ctx->invalid_key = true;
        return false;
    }
    memcpy(buf, key, key_len);
    buf[key_len] = '\0';
    if (strncmp(buf, "rh:", 3U) != 0)
    {
        ctx->invalid_key = true;
        return false;
    }
    char* end = nullptr;
    auto idx = strtoul(buf + 3U, &end, 10);
    if (end == buf + 3U || *end != '\0' || idx >= 64U)
    {
        ctx->invalid_key = true;
        return false;
    }
    if (ctx->seen[idx])
    {
        ctx->dup_found = true;
        return false;
    }
    ctx->seen[idx] = true;
    ctx->count++;
    return true;
}

static void test_wal_advanced_recovery_and_locking()
{
    printf("[TEST] WAL truncated payload, mid-file corruption, flock, everysec & rollback...\n");
    char wal_path[128] = {};
    (void)snprintf(wal_path, sizeof(wal_path), "/tmp/craft_kv_wal_adv_%ld.wal", (long)getpid());
    (void)unlink(wal_path);

    // 1. Truncated payload at EOF
    kv_wal_t wal = {};
    check_true(kv_wal_open(&wal, wal_path, KV_FSYNC_ALWAYS) == KV_OK, "open wal adv", __LINE__);
    check_true(kv_wal_append_set(&wal, "k1", 2U, "val1", 4U, KV_NO_EXPIRE) == KV_OK, "set k1", __LINE__);
    check_true(
        kv_wal_append_set(&wal, "k2", 2U, "0123456789abcdefghij", 20U, KV_NO_EXPIRE) == KV_OK,
        "set k2",
        __LINE__
    );
    kv_wal_close(&wal);

    struct stat st = {};
    check_true(stat(wal_path, &st) == 0 && st.st_size > 7, "stat before payload chop", __LINE__);
    auto chop_fd = open(wal_path, O_RDWR | O_CLOEXEC);
    check_true(chop_fd >= 0 && ftruncate(chop_fd, st.st_size - 7) == 0, "chop payload tail", __LINE__);
    if (chop_fd >= 0)
    {
        close(chop_fd);
    }

    kv_dict_t dict = {};
    check_true(kv_dict_init(&dict) == KV_OK, "init dict payload", __LINE__);
    check_true(kv_wal_open(&wal, wal_path, KV_FSYNC_EVERYSEC) == KV_OK, "reopen chopped wal", __LINE__);
    check_true(kv_wal_replay(&wal, &dict) == KV_OK, "replay chopped payload -> OK", __LINE__);
    check_true(wal.truncated_tail, "truncated_tail true for short payload", __LINE__);
    check_true(kv_dict_count(&dict) == 1U && kv_dict_exists(&dict, "k1", 2U), "k1 intact", __LINE__);
    check_true(!kv_dict_exists(&dict, "k2", 2U), "chopped k2 discarded", __LINE__);

    // 2. Exclusive flock prevents concurrent open
    kv_wal_t wal2 = {};
    check_true(kv_wal_open(&wal2, wal_path, KV_FSYNC_NO) == KV_ERR_IO, "second open blocked by flock", __LINE__);

    // 3. KV_FSYNC_EVERYSEC behavior
    check_true(kv_wal_append_set(&wal, "k3", 2U, "val3", 4U, KV_NO_EXPIRE) == KV_OK, "set k3", __LINE__);
    check_true(wal.dirty, "wal dirty after everysec append", __LINE__);
    kv_wal_maybe_sync(&wal);
    check_true(wal.dirty, "wal still dirty before 1s elapses", __LINE__);
    wal.last_sync_ms = kv_monotonic_ms() - 1'100;
    kv_wal_maybe_sync(&wal);
    check_true(!wal.dirty, "wal flushed after 1s elapsed", __LINE__);

    // Append k4 so we have 3 valid records (k1, k3, k4) for mid-file corruption check
    check_true(kv_wal_append_set(&wal, "k4", 2U, "val4", 4U, KV_NO_EXPIRE) == KV_OK, "set k4", __LINE__);
    kv_wal_close(&wal);
    kv_dict_destroy(&dict);

    // 4. Mid-file CRC corruption must return KV_ERR_CORRUPT without wiping record 3
    check_true(stat(wal_path, &st) == 0, "stat valid 3-record wal", __LINE__);
    auto orig_size = st.st_size;
    auto rec1_size = (off_t)(KV_WAL_HEADER_SIZE + 2U + 4U);
    auto corrupt_off = rec1_size + (off_t)KV_WAL_HEADER_SIZE; // key byte of record 2
    auto cfd = open(wal_path, O_RDWR | O_CLOEXEC);
    check_true(cfd >= 0, "open for mid-file crc flip", __LINE__);
    if (cfd >= 0)
    {
        uint8_t byte = 0U;
        check_true(pread(cfd, &byte, 1U, corrupt_off) == 1, "pread byte", __LINE__);
        byte ^= 0xFFU;
        check_true(pwrite(cfd, &byte, 1U, corrupt_off) == 1, "pwrite flipped byte", __LINE__);
        close(cfd);
    }

    check_true(kv_dict_init(&dict) == KV_OK, "init dict mid-corrupt", __LINE__);
    check_true(kv_wal_open(&wal, wal_path, KV_FSYNC_NO) == KV_OK, "reopen mid-corrupt wal", __LINE__);
    check_true(kv_wal_replay(&wal, &dict) == KV_ERR_CORRUPT, "mid-file CRC returns KV_ERR_CORRUPT", __LINE__);
    kv_wal_close(&wal);
    kv_dict_destroy(&dict);

    struct stat st_after = {};
    check_true(stat(wal_path, &st_after) == 0 && st_after.st_size == orig_size,
               "mid-file corruption did NOT truncate file", __LINE__);

    // 5. Invalid op byte in mid-file returns KV_ERR_CORRUPT
    cfd = open(wal_path, O_RDWR | O_CLOEXEC);
    if (cfd >= 0)
    {
        uint8_t bad_op = 99U;
        check_true(pwrite(cfd, &bad_op, 1U, rec1_size + 4) == 1, "pwrite invalid op", __LINE__);
        close(cfd);
    }
    check_true(kv_dict_init(&dict) == KV_OK, "init dict bad-op", __LINE__);
    check_true(kv_wal_open(&wal, wal_path, KV_FSYNC_NO) == KV_OK, "reopen bad-op wal", __LINE__);
    check_true(kv_wal_replay(&wal, &dict) == KV_ERR_CORRUPT, "invalid op returns KV_ERR_CORRUPT", __LINE__);
    kv_wal_close(&wal);
    kv_dict_destroy(&dict);
    check_true(stat(wal_path, &st_after) == 0 && st_after.st_size == orig_size,
               "invalid op did NOT truncate file", __LINE__);
    (void)unlink(wal_path);

    // 6. Partial-write rollback simulation using RLIMIT_FSIZE in isolated child process
    fflush(stdout);
    fflush(stderr);
    auto pid = fork();
    check_true(pid >= 0, "fork for partial-write rollback test", __LINE__);
    if (pid == 0)
    {
        int child_fail = 0;
        char rb_path[128] = {};
        (void)snprintf(rb_path, sizeof(rb_path), "/tmp/craft_kv_wal_rb_%ld.wal", (long)getpid());
        (void)unlink(rb_path);

        struct sigaction sa_ign = {};
        sa_ign.sa_handler = SIG_IGN;
        (void)sigemptyset(&sa_ign.sa_mask);
        (void)sigaction(SIGXFSZ, &sa_ign, nullptr);

        kv_wal_t rwal = {};
        if (kv_wal_open(&rwal, rb_path, KV_FSYNC_NO) != KV_OK)
        {
            child_fail++;
        }
        if (kv_wal_append_set(&rwal, "base", 4U, "ok", 2U, KV_NO_EXPIRE) != KV_OK)
        {
            child_fail++;
        }
        auto pre_size = rwal.bytes_written;

        struct rlimit old_lim = {};
        (void)getrlimit(RLIMIT_FSIZE, &old_lim);
        struct rlimit tight = old_lim;
        tight.rlim_cur = (rlim_t)(pre_size + 50U);
        if (setrlimit(RLIMIT_FSIZE, &tight) != 0)
        {
            child_fail++;
        }

        // Large payload (> 4 KiB stack frame) forces multi-write partial write -> EFBIG rollback.
        char big_val[5'000] = {};
        memset(big_val, 'Z', sizeof(big_val));
        if (kv_wal_append_set(&rwal, "big", 3U, big_val, sizeof(big_val), KV_NO_EXPIRE)
            != KV_ERR_IO)
        {
            child_fail++;
        }

        // Small single-write frame exceeding RLIMIT_FSIZE also rolls back cleanly.
        char mid_val[200] = {};
        memset(mid_val, 'Y', sizeof(mid_val));
        if (kv_wal_append_set(&rwal, "mid", 3U, mid_val, sizeof(mid_val), KV_NO_EXPIRE)
            != KV_ERR_IO)
        {
            child_fail++;
        }

        (void)setrlimit(RLIMIT_FSIZE, &old_lim);

        struct stat rb_st = {};
        if (stat(rb_path, &rb_st) != 0 || (uint64_t)rb_st.st_size != pre_size
            || rwal.bytes_written != pre_size)
        {
            child_fail++;
        }

        if (kv_wal_append_set(&rwal, "after", 5U, "good", 4U, KV_NO_EXPIRE) != KV_OK)
        {
            child_fail++;
        }
        kv_wal_close(&rwal);

        kv_dict_t rdict = {};
        if (kv_dict_init(&rdict) != KV_OK || kv_wal_open(&rwal, rb_path, KV_FSYNC_NO) != KV_OK
            || kv_wal_replay(&rwal, &rdict) != KV_OK || rwal.truncated_tail
            || kv_dict_count(&rdict) != 2U || !kv_dict_exists(&rdict, "base", 4U)
            || !kv_dict_exists(&rdict, "after", 5U))
        {
            child_fail++;
        }
        kv_wal_close(&rwal);
        kv_dict_destroy(&rdict);
        (void)unlink(rb_path);
        exit(child_fail == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    else if (pid > 0)
    {
        int wstatus = 0;
        check_true(waitpid(pid, &wstatus, 0) == pid, "waitpid partial-write child", __LINE__);
        check_true(
            WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0,
            "partial-write rollback child succeeded",
            __LINE__
        );
    }
}

static void test_dict_empty_shrink_and_active_rehash_foreach()
{
    printf("[TEST] Dict empty keys, shrink rehash, and exact-once foreach during rehash...\n");
    kv_dict_t dict = {};
    check_true(kv_dict_init(&dict) == KV_OK, "init dict", __LINE__);

    // Empty key and empty value
    check_true(kv_dict_set(&dict, "", 0U, "", 0U, KV_NO_EXPIRE) == KV_OK, "set empty key/val", __LINE__);
    kv_slice_t got = {};
    check_true(kv_dict_get(&dict, "", 0U, &got) == KV_OK && got.len == 0U, "get empty key/val", __LINE__);
    check_true(kv_dict_set(&dict, "", 0U, "nonempty", 8U, KV_NO_EXPIRE) == KV_OK, "overwrite empty key", __LINE__);
    check_true(
        kv_dict_get(&dict, "", 0U, &got) == KV_OK && got.len == 8U
        && memcmp(got.data, "nonempty", 8U) == 0,
        "get overwritten empty key",
        __LINE__
    );
    check_true(kv_dict_del(&dict, "", 0U), "del empty key", __LINE__);
    check_true(kv_dict_count(&dict) == 0U, "count 0 after empty key del", __LINE__);

    // Exact-once foreach while actively rehashing across ht[0] and ht[1]
    char kbuf[32] = {};
    for (size_t i = 0; i < 20U; ++i)
    {
        auto klen = (size_t)snprintf(kbuf, sizeof(kbuf), "rh:%zu", i);
        check_true(kv_dict_set(&dict, kbuf, klen, "v", 1U, KV_NO_EXPIRE) == KV_OK, "insert rh key", __LINE__);
    }
    check_true(kv_dict_is_rehashing(&dict), "dict actively rehashing after 20 inserts", __LINE__);
    seen_ctx_t sctx = {};
    check_true(kv_dict_foreach(&dict, seen_iter_cb, &sctx), "foreach during active rehash ok", __LINE__);
    check_true(!sctx.dup_found && !sctx.invalid_key && sctx.count == 20U, "exact 20 unique keys visited", __LINE__);

    // Grow then delete to trigger shrink
    kv_dict_destroy(&dict);
    check_true(kv_dict_init(&dict) == KV_OK, "re-init for shrink", __LINE__);
    for (size_t i = 0; i < 1'000U; ++i)
    {
        auto klen = (size_t)snprintf(kbuf, sizeof(kbuf), "sh:%zu", i);
        check_true(kv_dict_set(&dict, kbuf, klen, "v", 1U, KV_NO_EXPIRE) == KV_OK, "grow key", __LINE__);
    }
    while (kv_dict_is_rehashing(&dict))
    {
        (void)kv_dict_exists(&dict, "sh:0", 4U);
    }
    auto grown_size = dict.ht[0].size;
    check_true(grown_size >= 1'024U, "table grew >= 1024", __LINE__);

    for (size_t i = 10U; i < 1'000U; ++i)
    {
        auto klen = (size_t)snprintf(kbuf, sizeof(kbuf), "sh:%zu", i);
        check_true(kv_dict_del(&dict, kbuf, klen), "delete for shrink", __LINE__);
    }
    for (size_t i = 0; i < 100U && kv_dict_is_rehashing(&dict); ++i)
    {
        (void)kv_dict_exists(&dict, "sh:0", 4U);
    }
    check_true(dict.ht[0].size < grown_size, "table shrunk after deletions", __LINE__);
    check_true(kv_dict_count(&dict) == 10U, "10 keys remain after shrink", __LINE__);
    for (size_t i = 0; i < 10U; ++i)
    {
        auto klen = (size_t)snprintf(kbuf, sizeof(kbuf), "sh:%zu", i);
        check_true(kv_dict_exists(&dict, kbuf, klen), "surviving key exists after shrink", __LINE__);
    }
    kv_dict_destroy(&dict);

    // Active expire cycle during progressive rehash
    check_true(kv_dict_init(&dict) == KV_OK, "re-init for active expire during rehash", __LINE__);
    auto past = kv_now_ms() - 50;
    for (size_t i = 0; i < 40U; ++i)
    {
        auto klen = (size_t)snprintf(kbuf, sizeof(kbuf), "st:%zu", i);
        check_true(kv_dict_set(&dict, kbuf, klen, "x", 1U, past) == KV_OK, "insert stale rehash", __LINE__);
    }
    check_true(kv_dict_is_rehashing(&dict), "rehashing active during expire test", __LINE__);
    size_t swept = 0U;
    for (size_t c = 0; c < 40U && kv_dict_count(&dict) > 0U; ++c)
    {
        swept += kv_dict_active_expire_cycle(&dict, KV_ACTIVE_EXPIRE_SAMPLES);
    }
    check_true(swept == 40U && kv_dict_count(&dict) == 0U, "active expire swept all 40 during rehash", __LINE__);
    kv_dict_destroy(&dict);
}

static void test_resp_hardening_and_buf_cursor()
{
    printf("[TEST] RESP2 CRLF sanitization, escapes, edge replies & kv_buf read_pos cursor...\n");
    kv_buf_t buf = {};
    check_true(kv_resp_write_error(&buf, "ERR bad\r\n+INJECTED") == KV_OK, "write error sanitized", __LINE__);
    check_true(
        kv_buf_len(&buf) == strlen("-ERR bad  +INJECTED\r\n")
        && memcmp(kv_buf_data(&buf), "-ERR bad  +INJECTED\r\n", kv_buf_len(&buf)) == 0,
        "CRLF replaced with spaces in error reply",
        __LINE__
    );

    kv_buf_t pretty = {};
    size_t consumed = 0U;
    check_true(
        kv_resp_format_reply("$-1\r\n", 5U, &pretty, &consumed) == KV_RESP_OK
        && strcmp(kv_buf_data(&pretty), "(nil)") == 0,
        "format $-1 -> (nil)",
        __LINE__
    );
    check_true(
        kv_resp_format_reply("*-1\r\n", 5U, &pretty, &consumed) == KV_RESP_OK
        && strcmp(kv_buf_data(&pretty), "(nil)") == 0,
        "format *-1 -> (nil)",
        __LINE__
    );
    check_true(
        kv_resp_format_reply("*0\r\n", 4U, &pretty, &consumed) == KV_RESP_OK
        && strcmp(kv_buf_data(&pretty), "(empty array)") == 0,
        "format *0 -> (empty array)",
        __LINE__
    );
    check_true(
        kv_resp_format_reply(":123\r\n", 6U, &pretty, &consumed) == KV_RESP_OK
        && strcmp(kv_buf_data(&pretty), "(integer) 123") == 0,
        "format :123",
        __LINE__
    );
    check_true(
        kv_resp_format_reply(":-42\r\n", 6U, &pretty, &consumed) == KV_RESP_OK
        && strcmp(kv_buf_data(&pretty), "(integer) -42") == 0,
        "format :-42",
        __LINE__
    );
    check_true(kv_resp_format_reply(":+42\r\n", 6U, &pretty, &consumed) == KV_RESP_ERROR, "reject :+42", __LINE__);
    check_true(kv_resp_format_reply(":abc\r\n", 6U, &pretty, &consumed) == KV_RESP_ERROR, "reject :abc", __LINE__);
    check_true(kv_resp_format_reply("$-2\r\n", 5U, &pretty, &consumed) == KV_RESP_ERROR, "reject $-2", __LINE__);
    check_true(kv_resp_format_reply("*-2\r\n", 5U, &pretty, &consumed) == KV_RESP_ERROR, "reject *-2", __LINE__);
    check_true(
        kv_resp_format_reply("*999999999\r\n", 12U, &pretty, &consumed) == KV_RESP_INCOMPLETE,
        "oversized incomplete array returns INCOMPLETE immediately",
        __LINE__
    );
    check_true(
        kv_resp_format_reply("BAD", 3U, &pretty, &consumed) == KV_RESP_ERROR,
        "unknown reply lead byte errors immediately",
        __LINE__
    );

    // Inline quote escapes & post-quote validation
    kv_resp_cmd_t cmd = {};
    kv_resp_cmd_init(&cmd);
    constexpr char ESC_CMD[] = "SET k \"a \\\"b\\\" \\\\c\"\r\n";
    check_true(
        kv_resp_parse_command(ESC_CMD, sizeof(ESC_CMD) - 1U, &cmd) == KV_RESP_OK
        && cmd.argc == 3U && cmd.argv[2].len == 8U
        && memcmp(cmd.argv[2].data, "a \"b\" \\c", 8U) == 0,
        "inline escaped quote and backslash",
        __LINE__
    );
    constexpr char BAD_POST_QUOTE[] = "SET k \"foo\"bar\r\n";
    check_true(
        kv_resp_parse_command(BAD_POST_QUOTE, sizeof(BAD_POST_QUOTE) - 1U, &cmd) == KV_RESP_ERROR,
        "SET k \"foo\"bar rejected",
        __LINE__
    );
    constexpr char BAD_DANGLING_ESC[] = "SET k \"abc\\\r\n";
    check_true(
        kv_resp_parse_command(BAD_DANGLING_ESC, sizeof(BAD_DANGLING_ESC) - 1U, &cmd) == KV_RESP_ERROR,
        "dangling backslash rejected",
        __LINE__
    );
    constexpr char BAD_PLUS_ARGC[] = "*+1\r\n$4\r\nPING\r\n";
    check_true(
        kv_resp_parse_command(BAD_PLUS_ARGC, sizeof(BAD_PLUS_ARGC) - 1U, &cmd) == KV_RESP_ERROR,
        "leading + rejected in multibulk argc",
        __LINE__
    );
    kv_resp_cmd_free(&cmd);

    // kv_buf_t read_pos cursor compaction test
    kv_buf_clear(&buf);
    for (int i = 0; i < 1'000; ++i)
    {
        check_true(kv_buf_append(&buf, "0123456789", 10U) == KV_OK, "cursor append", __LINE__);
        if (i >= 5)
        {
            kv_buf_consume(&buf, 10U);
        }
    }
    check_true(kv_buf_len(&buf) == 50U, "cursor keeps exact unread length", __LINE__);
    check_true(
        memcmp(kv_buf_data(&buf), "01234567890123456789", 20U) == 0,
        "cursor unread bytes intact",
        __LINE__
    );

    kv_buf_free(&buf);
    kv_buf_free(&pretty);
}

static void test_server_wal_first_ttl_and_sanitization()
{
    printf("[TEST] Server WAL-first rollback, EXPIRE<=0, SET PX, replica EXPIRE & encode_set...\n");
    char wal_path[128] = {};
    (void)snprintf(wal_path, sizeof(wal_path), "/tmp/craft_kv_srv_adv_%ld.wal", (long)getpid());
    (void)unlink(wal_path);

    kv_server_t srv = {};
    check_true(kv_server_init_headless(&srv, wal_path, KV_FSYNC_NO) == KV_OK, "init srv adv", __LINE__);
    kv_buf_t out = {};

    // SET PX millisecond expiration
    exec_inline_cmd(&srv, "SET pxkey temp PX 120\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "+OK\r\n") == 0, "SET PX -> +OK", __LINE__);
    exec_inline_cmd(&srv, "GET pxkey\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "$4\r\ntemp\r\n") == 0, "SET PX readable immediately", __LINE__);
    sleep_ms(160);
    exec_inline_cmd(&srv, "GET pxkey\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "$-1\r\n") == 0, "SET PX expired after 160ms", __LINE__);

    // Leading '+' rejected in EX / EXPIRE
    exec_inline_cmd(&srv, "SET plusk v EX +10\r\n", false, &out);
    check_true(strncmp(kv_buf_data(&out), "-ERR", 4U) == 0, "SET EX +10 rejected", __LINE__);
    exec_inline_cmd(&srv, "SET expk val\r\n", false, &out);
    exec_inline_cmd(&srv, "EXPIRE expk +10\r\n", false, &out);
    check_true(strncmp(kv_buf_data(&out), "-ERR", 4U) == 0, "EXPIRE +10 rejected", __LINE__);

    // EXPIRE <= 0 deletes key
    exec_inline_cmd(&srv, "EXPIRE expk 0\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), ":1\r\n") == 0, "EXPIRE 0 -> :1", __LINE__);
    exec_inline_cmd(&srv, "GET expk\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "$-1\r\n") == 0, "EXPIRE 0 deleted key", __LINE__);

    exec_inline_cmd(&srv, "SET expk2 val2\r\n", false, &out);
    exec_inline_cmd(&srv, "EXPIRE expk2 -5\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), ":1\r\n") == 0, "EXPIRE -5 -> :1", __LINE__);
    exec_inline_cmd(&srv, "GET expk2\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "$-1\r\n") == 0, "EXPIRE -5 deleted key", __LINE__);

    // INFO section & excessive args validation
    exec_inline_cmd(&srv, "INFO server\r\n", false, &out);
    check_true(strstr(kv_buf_data(&out), "# Server") != nullptr, "INFO server has # Server", __LINE__);
    check_true(strstr(kv_buf_data(&out), "# Keyspace") == nullptr, "INFO server excludes # Keyspace", __LINE__);
    exec_inline_cmd(&srv, "INFO a b\r\n", false, &out);
    check_true(strncmp(kv_buf_data(&out), "-ERR", 4U) == 0, "INFO with excessive args rejected", __LINE__);

    // Unknown command with CRLF does not inject a second RESP2 frame
    kv_slice_t bad_cmd = {.data = "BAD\r\n+FAKE", .len = 10U};
    kv_buf_clear(&out);
    kv_server_exec_command(&srv, &bad_cmd, 1U, false, &out);
    const char* first_crlf = strstr(kv_buf_data(&out), "\r\n");
    check_true(
        first_crlf != nullptr && (size_t)(first_crlf - kv_buf_data(&out)) + 2U == kv_buf_len(&out),
        "unknown command with CRLF emits exactly one RESP2 frame",
        __LINE__
    );

    // kv_server_encode_set_command with already-expired timestamp emits DEL (never immortal SET)
    kv_buf_t wire = {};
    check_true(
        kv_server_encode_set_command(&wire, "dead", 4U, "x", 1U, kv_now_ms() - 10) == KV_OK,
        "encode expired set",
        __LINE__
    );
    check_true(
        strstr(kv_buf_data(&wire), "*2\r\n$3\r\nDEL\r\n$4\r\ndead\r\n") != nullptr,
        "expired key encoded as DEL, not immortal SET",
        __LINE__
    );
    kv_buf_free(&wire);

    // WAL-first consistency: force WAL write failure via read-only fd and verify memory untouched
    exec_inline_cmd(&srv, "SET keep original\r\n", false, &out);
    int saved_fd = srv.wal.fd;
    int ro_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    check_true(ro_fd >= 0, "open read-only /dev/null", __LINE__);
    srv.wal.fd = ro_fd;

    exec_inline_cmd(&srv, "SET keep mutated\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "-ERR WAL write failed\r\n") == 0, "SET fails on WAL error", __LINE__);
    exec_inline_cmd(&srv, "GET keep\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "$8\r\noriginal\r\n") == 0, "SET WAL failure left memory unchanged", __LINE__);

    exec_inline_cmd(&srv, "DEL keep\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "-ERR WAL write failed\r\n") == 0, "DEL fails on WAL error", __LINE__);
    exec_inline_cmd(&srv, "EXISTS keep\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), ":1\r\n") == 0, "DEL WAL failure left key present", __LINE__);

    exec_inline_cmd(&srv, "EXPIRE keep 60\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "-ERR WAL write failed\r\n") == 0, "EXPIRE >0 fails on WAL error", __LINE__);
    exec_inline_cmd(&srv, "TTL keep\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), ":-1\r\n") == 0, "EXPIRE >0 WAL failure left TTL persistent", __LINE__);

    exec_inline_cmd(&srv, "EXPIRE keep 0\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), "-ERR WAL write failed\r\n") == 0, "EXPIRE <=0 fails on WAL error", __LINE__);
    exec_inline_cmd(&srv, "EXISTS keep\r\n", false, &out);
    check_true(strcmp(kv_buf_data(&out), ":1\r\n") == 0, "EXPIRE <=0 WAL failure left key present", __LINE__);

    close(ro_fd);
    srv.wal.fd = saved_fd;

    // Replica READONLY check on EXPIRE
    check_true(kv_server_set_replicaof(&srv, "127.0.0.1", 6379U) == KV_OK, "set replicaof headless", __LINE__);
    exec_inline_cmd(&srv, "EXPIRE keep 10\r\n", false, &out);
    check_true(strncmp(kv_buf_data(&out), "-READONLY", 9U) == 0, "EXPIRE rejected with -READONLY on replica", __LINE__);

    kv_buf_free(&out);
    kv_server_destroy(&srv);
    (void)unlink(wal_path);
}

int main()
{
    test_crc32_known_vector();
    test_dict_basic_and_binary_safety();
    test_dict_progressive_rehash_5000();
    test_dict_ttl_lazy_and_active();
    test_wal_replay_torn_tail_and_compact();
    test_wal_advanced_recovery_and_locking();
    test_dict_empty_shrink_and_active_rehash_foreach();
    test_resp_streaming_inline_and_format();
    test_resp_hardening_and_buf_cursor();
    test_server_commands_and_readonly();
    test_server_wal_first_ttl_and_sanitization();

    if (g_test_failures == 0)
    {
        printf("\nALL stage09_craft_kv_test CHECKS PASSED!\n");
        return EXIT_SUCCESS;
    }
    fprintf(stderr, "\nstage09_craft_kv_test FAILED with %d failure(s).\n", g_test_failures);
    return EXIT_FAILURE;
}
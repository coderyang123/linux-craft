#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kv_wal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr int64_t KV_WAL_EVERYSEC_MS = 1'000;
constexpr size_t KV_WAL_STACK_FRAME_CAP = 4'096U;

static_assert(KV_WAL_HEADER_SIZE == 21U);

// Precomputed IEEE 802.3 CRC-32 (polynomial 0xEDB88320) lookup table.
static constexpr uint32_t KV_WAL_CRC32_TABLE[256] = {
    0x00000000U, 0x77073096U, 0xEE0E612CU, 0x990951BAU,
    0x076DC419U, 0x706AF48FU, 0xE963A535U, 0x9E6495A3U,
    0x0EDB8832U, 0x79DCB8A4U, 0xE0D5E91EU, 0x97D2D988U,
    0x09B64C2BU, 0x7EB17CBDU, 0xE7B82D07U, 0x90BF1D91U,
    0x1DB71064U, 0x6AB020F2U, 0xF3B97148U, 0x84BE41DEU,
    0x1ADAD47DU, 0x6DDDE4EBU, 0xF4D4B551U, 0x83D385C7U,
    0x136C9856U, 0x646BA8C0U, 0xFD62F97AU, 0x8A65C9ECU,
    0x14015C4FU, 0x63066CD9U, 0xFA0F3D63U, 0x8D080DF5U,
    0x3B6E20C8U, 0x4C69105EU, 0xD56041E4U, 0xA2677172U,
    0x3C03E4D1U, 0x4B04D447U, 0xD20D85FDU, 0xA50AB56BU,
    0x35B5A8FAU, 0x42B2986CU, 0xDBBBC9D6U, 0xACBCF940U,
    0x32D86CE3U, 0x45DF5C75U, 0xDCD60DCFU, 0xABD13D59U,
    0x26D930ACU, 0x51DE003AU, 0xC8D75180U, 0xBFD06116U,
    0x21B4F4B5U, 0x56B3C423U, 0xCFBA9599U, 0xB8BDA50FU,
    0x2802B89EU, 0x5F058808U, 0xC60CD9B2U, 0xB10BE924U,
    0x2F6F7C87U, 0x58684C11U, 0xC1611DABU, 0xB6662D3DU,
    0x76DC4190U, 0x01DB7106U, 0x98D220BCU, 0xEFD5102AU,
    0x71B18589U, 0x06B6B51FU, 0x9FBFE4A5U, 0xE8B8D433U,
    0x7807C9A2U, 0x0F00F934U, 0x9609A88EU, 0xE10E9818U,
    0x7F6A0DBBU, 0x086D3D2DU, 0x91646C97U, 0xE6635C01U,
    0x6B6B51F4U, 0x1C6C6162U, 0x856530D8U, 0xF262004EU,
    0x6C0695EDU, 0x1B01A57BU, 0x8208F4C1U, 0xF50FC457U,
    0x65B0D9C6U, 0x12B7E950U, 0x8BBEB8EAU, 0xFCB9887CU,
    0x62DD1DDFU, 0x15DA2D49U, 0x8CD37CF3U, 0xFBD44C65U,
    0x4DB26158U, 0x3AB551CEU, 0xA3BC0074U, 0xD4BB30E2U,
    0x4ADFA541U, 0x3DD895D7U, 0xA4D1C46DU, 0xD3D6F4FBU,
    0x4369E96AU, 0x346ED9FCU, 0xAD678846U, 0xDA60B8D0U,
    0x44042D73U, 0x33031DE5U, 0xAA0A4C5FU, 0xDD0D7CC9U,
    0x5005713CU, 0x270241AAU, 0xBE0B1010U, 0xC90C2086U,
    0x5768B525U, 0x206F85B3U, 0xB966D409U, 0xCE61E49FU,
    0x5EDEF90EU, 0x29D9C998U, 0xB0D09822U, 0xC7D7A8B4U,
    0x59B33D17U, 0x2EB40D81U, 0xB7BD5C3BU, 0xC0BA6CADU,
    0xEDB88320U, 0x9ABFB3B6U, 0x03B6E20CU, 0x74B1D29AU,
    0xEAD54739U, 0x9DD277AFU, 0x04DB2615U, 0x73DC1683U,
    0xE3630B12U, 0x94643B84U, 0x0D6D6A3EU, 0x7A6A5AA8U,
    0xE40ECF0BU, 0x9309FF9DU, 0x0A00AE27U, 0x7D079EB1U,
    0xF00F9344U, 0x8708A3D2U, 0x1E01F268U, 0x6906C2FEU,
    0xF762575DU, 0x806567CBU, 0x196C3671U, 0x6E6B06E7U,
    0xFED41B76U, 0x89D32BE0U, 0x10DA7A5AU, 0x67DD4ACCU,
    0xF9B9DF6FU, 0x8EBEEFF9U, 0x17B7BE43U, 0x60B08ED5U,
    0xD6D6A3E8U, 0xA1D1937EU, 0x38D8C2C4U, 0x4FDFF252U,
    0xD1BB67F1U, 0xA6BC5767U, 0x3FB506DDU, 0x48B2364BU,
    0xD80D2BDAU, 0xAF0A1B4CU, 0x36034AF6U, 0x41047A60U,
    0xDF60EFC3U, 0xA867DF55U, 0x316E8EEFU, 0x4669BE79U,
    0xCB61B38CU, 0xBC66831AU, 0x256FD2A0U, 0x5268E236U,
    0xCC0C7795U, 0xBB0B4703U, 0x220216B9U, 0x5505262FU,
    0xC5BA3BBEU, 0xB2BD0B28U, 0x2BB45A92U, 0x5CB36A04U,
    0xC2D7FFA7U, 0xB5D0CF31U, 0x2CD99E8BU, 0x5BDEAE1DU,
    0x9B64C2B0U, 0xEC63F226U, 0x756AA39CU, 0x026D930AU,
    0x9C0906A9U, 0xEB0E363FU, 0x72076785U, 0x05005713U,
    0x95BF4A82U, 0xE2B87A14U, 0x7BB12BAEU, 0x0CB61B38U,
    0x92D28E9BU, 0xE5D5BE0DU, 0x7CDCEFB7U, 0x0BDBDF21U,
    0x86D3D2D4U, 0xF1D4E242U, 0x68DDB3F8U, 0x1FDA836EU,
    0x81BE16CDU, 0xF6B9265BU, 0x6FB077E1U, 0x18B74777U,
    0x88085AE6U, 0xFF0F6A70U, 0x66063BCAU, 0x11010B5CU,
    0x8F659EFFU, 0xF862AE69U, 0x616BFFD3U, 0x166CCF45U,
    0xA00AE278U, 0xD70DD2EEU, 0x4E048354U, 0x3903B3C2U,
    0xA7672661U, 0xD06016F7U, 0x4969474DU, 0x3E6E77DBU,
    0xAED16A4AU, 0xD9D65ADCU, 0x40DF0B66U, 0x37D83BF0U,
    0xA9BCAE53U, 0xDEBB9EC5U, 0x47B2CF7FU, 0x30B5FFE9U,
    0xBDBDF21CU, 0xCABAC28AU, 0x53B39330U, 0x24B4A3A6U,
    0xBAD03605U, 0xCDD70693U, 0x54DE5729U, 0x23D967BFU,
    0xB3667A2EU, 0xC4614AB8U, 0x5D681B02U, 0x2A6F2B94U,
    0xB40BBE37U, 0xC30C8EA1U, 0x5A05DF1BU, 0x2D02EF8DU,
};

[[nodiscard]] static uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; ++i)
    {
        crc = KV_WAL_CRC32_TABLE[(crc ^ data[i]) & 0xFFU] ^ (crc >> 8);
    }
    return crc;
}

uint32_t kv_crc32(const uint8_t* data, size_t len)
{
    if (data == nullptr || len == 0U)
    {
        return 0U;
    }
    return ~crc32_update(0xFFFF'FFFFU, data, len);
}

static void put_u32_le(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)(v & 0xFFU);
    out[1] = (uint8_t)((v >> 8) & 0xFFU);
    out[2] = (uint8_t)((v >> 16) & 0xFFU);
    out[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void put_u64_le(uint8_t out[8], uint64_t v)
{
    for (unsigned i = 0; i < 8U; ++i)
    {
        out[i] = (uint8_t)((v >> (i * 8U)) & 0xFFU);
    }
}

[[nodiscard]] static uint32_t get_u32_le(const uint8_t in[4])
{
    return (uint32_t)in[0]
        | ((uint32_t)in[1] << 8)
        | ((uint32_t)in[2] << 16)
        | ((uint32_t)in[3] << 24);
}

[[nodiscard]] static uint64_t get_u64_le(const uint8_t in[8])
{
    uint64_t v = 0U;
    for (unsigned i = 0; i < 8U; ++i)
    {
        v |= ((uint64_t)in[i] << (i * 8U));
    }
    return v;
}

[[nodiscard]] static enum KvStatus write_all_fd(int fd, const uint8_t* data, size_t len)
{
    size_t written = 0U;
    while (written < len)
    {
        auto n = write(fd, data + written, len - written);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return KV_ERR_IO;
        }
        if (n == 0)
        {
            return KV_ERR_IO;
        }
        written += (size_t)n;
    }
    return KV_OK;
}

[[nodiscard]] static int read_exact_fd(int fd, uint8_t* buf, size_t n, size_t* out_read)
{
    size_t total = 0U;
    while (total < n)
    {
        auto r = read(fd, buf + total, n - total);
        if (r < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            *out_read = total;
            return -1;
        }
        if (r == 0)
        {
            break;
        }
        total += (size_t)r;
    }
    *out_read = total;
    return 0;
}

[[nodiscard]] static enum KvStatus write_wal_record_fd(
    int fd,
    enum KvWalOp op,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms,
    size_t* out_total_bytes
)
{
    if (key_len > KV_MAX_KEY_LEN || val_len > KV_MAX_VAL_LEN)
    {
        return KV_ERR_INVALID;
    }

    uint8_t hdr[KV_WAL_HEADER_SIZE] = {};
    hdr[4] = (uint8_t)op;
    put_u32_le(hdr + 5, (uint32_t)key_len);
    put_u32_le(hdr + 9, (uint32_t)val_len);
    put_u64_le(hdr + 13, (uint64_t)expire_at_ms);

    uint32_t crc = 0xFFFF'FFFFU;
    crc = crc32_update(crc, hdr + 4, KV_WAL_HEADER_SIZE - 4U);
    if (key_len > 0U)
    {
        crc = crc32_update(crc, (const uint8_t*)key, key_len);
    }
    if (val_len > 0U)
    {
        crc = crc32_update(crc, (const uint8_t*)val, val_len);
    }
    put_u32_le(hdr, ~crc);

    auto total_len = KV_WAL_HEADER_SIZE + key_len + val_len;
    if (total_len <= KV_WAL_STACK_FRAME_CAP)
    {
        uint8_t frame[KV_WAL_STACK_FRAME_CAP] = {};
        memcpy(frame, hdr, KV_WAL_HEADER_SIZE);
        if (key_len > 0U)
        {
            memcpy(frame + KV_WAL_HEADER_SIZE, key, key_len);
        }
        if (val_len > 0U)
        {
            memcpy(frame + KV_WAL_HEADER_SIZE + key_len, val, val_len);
        }
        auto rc = write_all_fd(fd, frame, total_len);
        if (rc != KV_OK)
        {
            return rc;
        }
    }
    else
    {
        auto rc = write_all_fd(fd, hdr, KV_WAL_HEADER_SIZE);
        if (rc != KV_OK)
        {
            return rc;
        }
        if (key_len > 0U)
        {
            rc = write_all_fd(fd, (const uint8_t*)key, key_len);
            if (rc != KV_OK)
            {
                return rc;
            }
        }
        if (val_len > 0U)
        {
            rc = write_all_fd(fd, (const uint8_t*)val, val_len);
            if (rc != KV_OK)
            {
                return rc;
            }
        }
    }

    if (out_total_bytes != nullptr)
    {
        *out_total_bytes = total_len;
    }
    return KV_OK;
}

[[nodiscard]] static enum KvStatus fsync_parent_dir(const char* file_path)
{
    const char* slash = strrchr(file_path, '/');
    char* dir_path = nullptr;
    if (slash == nullptr)
    {
        dir_path = strdup(".");
    }
    else if (slash == file_path)
    {
        dir_path = strdup("/");
    }
    else
    {
        auto dir_len = (size_t)(slash - file_path);
        dir_path = malloc(dir_len + 1U);
        if (dir_path != nullptr)
        {
            memcpy(dir_path, file_path, dir_len);
            dir_path[dir_len] = '\0';
        }
    }
    if (dir_path == nullptr)
    {
        return KV_ERR_OOM;
    }
    auto dir_fd = open(dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    free(dir_path);
    if (dir_fd < 0)
    {
        return KV_ERR_IO;
    }
    int sync_rc = fsync(dir_fd);
    int close_rc = close(dir_fd);
    if (sync_rc < 0 || close_rc < 0)
    {
        return KV_ERR_IO;
    }
    return KV_OK;
}

enum KvStatus kv_wal_open(kv_wal_t* wal, const char* path, enum KvFsyncPolicy policy)
{
    if (wal == nullptr)
    {
        return KV_ERR_INVALID;
    }
    *wal = (kv_wal_t)
    {
    };
    wal->fd = -1;
    wal->fsync_policy = policy;
    wal->last_sync_ms = kv_monotonic_ms();

    if (path == nullptr || path[0] == '\0')
    {
        return KV_OK;
    }

    auto fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        return KV_ERR_IO;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) < 0)
    {
        close(fd);
        return KV_ERR_IO;
    }

    struct stat st = {};
    if (fstat(fd, &st) < 0)
    {
        close(fd);
        return KV_ERR_IO;
    }

    if (lseek(fd, 0, SEEK_END) < 0)
    {
        close(fd);
        return KV_ERR_IO;
    }

    wal->path = strdup(path);
    if (wal->path == nullptr)
    {
        close(fd);
        return KV_ERR_OOM;
    }
    wal->fd = fd;
    wal->bytes_written = st.st_size > 0 ? (uint64_t)st.st_size : 0U;
    return KV_OK;
}

void kv_wal_close(kv_wal_t* wal)
{
    if (wal == nullptr)
    {
        return;
    }
    if (wal->fd >= 0)
    {
        if (wal->dirty)
        {
            (void)kv_wal_sync(wal);
        }
        (void)flock(wal->fd, LOCK_UN);
        close(wal->fd);
        wal->fd = -1;
    }
    free(wal->path);
    wal->path = nullptr;
    wal->dirty = false;
}

[[nodiscard]] static enum KvStatus wal_append_record(
    kv_wal_t* wal,
    enum KvWalOp op,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms
)
{
    if (wal == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (wal->fd < 0)
    {
        return KV_OK;
    }
    if (key_len > KV_MAX_KEY_LEN || val_len > KV_MAX_VAL_LEN)
    {
        return KV_ERR_INVALID;
    }

    auto pre_offset = lseek(wal->fd, 0, SEEK_CUR);
    if (pre_offset < 0)
    {
        return KV_ERR_IO;
    }

    size_t written = 0U;
    auto rc = write_wal_record_fd(wal->fd, op, key, key_len, val, val_len, expire_at_ms, &written);
    if (rc != KV_OK)
    {
        // Roll back any partially written torn record so subsequent appends stay aligned.
        (void)ftruncate(wal->fd, pre_offset);
        (void)lseek(wal->fd, pre_offset, SEEK_SET);
        return rc;
    }
    wal->bytes_written += written;
    wal->dirty = true;

    if (wal->fsync_policy == KV_FSYNC_ALWAYS)
    {
        return kv_wal_sync(wal);
    }
    return KV_OK;
}

enum KvStatus kv_wal_append_set(
    kv_wal_t* wal,
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms
)
{
    return wal_append_record(wal, KV_WAL_OP_SET, key, key_len, val, val_len, expire_at_ms);
}

enum KvStatus kv_wal_append_del(kv_wal_t* wal, const char* key, size_t key_len)
{
    return wal_append_record(wal, KV_WAL_OP_DEL, key, key_len, nullptr, 0U, KV_NO_EXPIRE);
}

enum KvStatus kv_wal_replay(kv_wal_t* wal, kv_dict_t* dict)
{
    if (wal == nullptr || dict == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (wal->fd < 0)
    {
        return KV_OK;
    }

    struct stat st = {};
    if (fstat(wal->fd, &st) < 0)
    {
        return KV_ERR_IO;
    }
    off_t file_size = st.st_size > 0 ? st.st_size : 0;

    if (lseek(wal->fd, 0, SEEK_SET) < 0)
    {
        return KV_ERR_IO;
    }

    wal->replayed_records = 0U;
    wal->truncated_tail = false;

    off_t last_good_offset = 0;
    uint8_t* payload = nullptr;
    size_t payload_cap = 0U;
    bool truncated = false;
    enum KvStatus status = KV_OK;
    auto now_ms = kv_now_ms();

    for (;;)
    {
        uint8_t hdr[KV_WAL_HEADER_SIZE] = {};
        size_t got = 0U;
        if (read_exact_fd(wal->fd, hdr, KV_WAL_HEADER_SIZE, &got) < 0)
        {
            status = KV_ERR_IO;
            break;
        }
        if (got == 0U)
        {
            break;
        }
        if (got < KV_WAL_HEADER_SIZE)
        {
            // Short header at EOF: safe torn-tail truncation.
            truncated = true;
            break;
        }

        auto expected_crc = get_u32_le(hdr);
        auto op = hdr[4];
        auto key_len = (size_t)get_u32_le(hdr + 5);
        auto val_len = (size_t)get_u32_le(hdr + 9);
        auto expire_at_ms = (int64_t)get_u64_le(hdr + 13);

        bool op_valid = (op == (uint8_t)KV_WAL_OP_SET)
            || (op == (uint8_t)KV_WAL_OP_DEL && val_len == 0U);
        if (!op_valid || key_len > KV_MAX_KEY_LEN || val_len > KV_MAX_VAL_LEN)
        {
            // Invalid header metadata indicates corruption; never silently wipe trailing records.
            status = KV_ERR_CORRUPT;
            break;
        }

        auto payload_len = key_len + val_len;
        if (payload_len > payload_cap)
        {
            uint8_t* grown = realloc(payload, payload_len);
            if (grown == nullptr)
            {
                status = KV_ERR_OOM;
                break;
            }
            payload = grown;
            payload_cap = payload_len;
        }

        if (payload_len > 0U)
        {
            size_t payload_got = 0U;
            if (read_exact_fd(wal->fd, payload, payload_len, &payload_got) < 0)
            {
                status = KV_ERR_IO;
                break;
            }
            if (payload_got < payload_len)
            {
                // Short payload at EOF: safe torn-tail truncation.
                truncated = true;
                break;
            }
        }

        uint32_t crc = 0xFFFF'FFFFU;
        crc = crc32_update(crc, hdr + 4, KV_WAL_HEADER_SIZE - 4U);
        if (payload_len > 0U)
        {
            crc = crc32_update(crc, payload, payload_len);
        }
        if (~crc != expected_crc)
        {
            off_t record_end = last_good_offset + (off_t)(KV_WAL_HEADER_SIZE + payload_len);
            if (record_end < file_size)
            {
                // Mid-file corruption: bytes exist beyond this record; refuse to wipe them.
                status = KV_ERR_CORRUPT;
                break;
            }
            // Single torn record at the very end of the file: safe to truncate.
            truncated = true;
            break;
        }

        auto key_ptr = key_len > 0U ? (const char*)payload : "";
        auto val_ptr = val_len > 0U ? (const char*)(payload + key_len) : "";

        if (op == (uint8_t)KV_WAL_OP_SET)
        {
            if (expire_at_ms == KV_NO_EXPIRE || expire_at_ms > now_ms)
            {
                auto set_rc = kv_dict_set(dict, key_ptr, key_len, val_ptr, val_len, expire_at_ms);
                if (set_rc != KV_OK)
                {
                    status = set_rc;
                    break;
                }
            }
            else
            {
                (void)kv_dict_del(dict, key_ptr, key_len);
            }
        }
        else
        {
            (void)kv_dict_del(dict, key_ptr, key_len);
        }

        last_good_offset += (off_t)(KV_WAL_HEADER_SIZE + payload_len);
        wal->replayed_records++;
    }

    free(payload);
    if (status != KV_OK)
    {
        return status;
    }

    if (truncated)
    {
        if (ftruncate(wal->fd, last_good_offset) < 0 || fsync(wal->fd) < 0)
        {
            return KV_ERR_IO;
        }
        wal->truncated_tail = true;
    }
    if (lseek(wal->fd, last_good_offset, SEEK_SET) < 0)
    {
        return KV_ERR_IO;
    }
    wal->bytes_written = last_good_offset > 0 ? (uint64_t)last_good_offset : 0U;
    return KV_OK;
}

enum KvStatus kv_wal_sync(kv_wal_t* wal)
{
    if (wal == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (wal->fd < 0)
    {
        return KV_OK;
    }
    if (fdatasync(wal->fd) < 0)
    {
        return KV_ERR_IO;
    }
    wal->dirty = false;
    wal->last_sync_ms = kv_monotonic_ms();
    return KV_OK;
}

void kv_wal_maybe_sync(kv_wal_t* wal)
{
    if (wal == nullptr || wal->fd < 0 || !wal->dirty)
    {
        return;
    }
    if (wal->fsync_policy != KV_FSYNC_EVERYSEC)
    {
        return;
    }
    if ((kv_monotonic_ms() - wal->last_sync_ms) >= KV_WAL_EVERYSEC_MS)
    {
        (void)kv_wal_sync(wal);
    }
}

typedef struct wal_compact_ctx
{
    int tmp_fd;
    uint64_t bytes_written;
    enum KvStatus status;
} wal_compact_ctx_t;

static bool wal_compact_cb(
    const char* key,
    size_t key_len,
    const char* val,
    size_t val_len,
    int64_t expire_at_ms,
    void* raw_ctx
)
{
    auto ctx = (wal_compact_ctx_t*)raw_ctx;
    size_t written = 0U;
    auto rc = write_wal_record_fd(
        ctx->tmp_fd, KV_WAL_OP_SET, key, key_len, val, val_len, expire_at_ms, &written
    );
    if (rc != KV_OK)
    {
        ctx->status = rc;
        return false;
    }
    ctx->bytes_written += written;
    return true;
}

enum KvStatus kv_wal_compact(kv_wal_t* wal, const kv_dict_t* dict)
{
    if (wal == nullptr || dict == nullptr)
    {
        return KV_ERR_INVALID;
    }
    if (wal->fd < 0 || wal->path == nullptr)
    {
        return KV_OK;
    }

    auto needed = snprintf(nullptr, 0U, "%s.tmp.XXXXXX", wal->path);
    if (needed < 0)
    {
        return KV_ERR_IO;
    }
    char* tmp_path = malloc((size_t)needed + 1U);
    if (tmp_path == nullptr)
    {
        return KV_ERR_OOM;
    }
    (void)snprintf(tmp_path, (size_t)needed + 1U, "%s.tmp.XXXXXX", wal->path);

    // mkostemp creates the file with O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC and mode 0600,
    // refusing to follow a trailing symlink at the temp path.
    auto tmp_fd = mkostemp(tmp_path, O_CLOEXEC);
    if (tmp_fd < 0)
    {
        free(tmp_path);
        return KV_ERR_IO;
    }

    struct stat tmp_st = {};
    if (fstat(tmp_fd, &tmp_st) < 0 || !S_ISREG(tmp_st.st_mode))
    {
        close(tmp_fd);
        (void)unlink(tmp_path);
        free(tmp_path);
        return KV_ERR_IO;
    }

    wal_compact_ctx_t ctx = {
        .tmp_fd = tmp_fd,
        .bytes_written = 0U,
        .status = KV_OK,
    };
    (void)kv_dict_foreach(dict, wal_compact_cb, &ctx);

    if (ctx.status != KV_OK)
    {
        close(tmp_fd);
        (void)unlink(tmp_path);
        free(tmp_path);
        return ctx.status;
    }

    if (fsync(tmp_fd) < 0)
    {
        close(tmp_fd);
        (void)unlink(tmp_path);
        free(tmp_path);
        return KV_ERR_IO;
    }
    if (close(tmp_fd) < 0)
    {
        (void)unlink(tmp_path);
        free(tmp_path);
        return KV_ERR_IO;
    }

    if (rename(tmp_path, wal->path) < 0)
    {
        (void)unlink(tmp_path);
        free(tmp_path);
        return KV_ERR_IO;
    }
    free(tmp_path);

    auto dir_rc = fsync_parent_dir(wal->path);

    auto new_fd = open(wal->path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (new_fd < 0 || flock(new_fd, LOCK_EX | LOCK_NB) < 0 || lseek(new_fd, 0, SEEK_END) < 0)
    {
        if (new_fd >= 0)
        {
            close(new_fd);
        }
        // Rename already replaced wal->path; never keep writing to the unlinked old inode.
        (void)flock(wal->fd, LOCK_UN);
        close(wal->fd);
        wal->fd = -1;
        return KV_ERR_IO;
    }

    (void)flock(wal->fd, LOCK_UN);
    close(wal->fd);
    wal->fd = new_fd;
    wal->bytes_written = ctx.bytes_written;
    wal->dirty = (dir_rc != KV_OK);
    if (dir_rc == KV_OK)
    {
        wal->last_sync_ms = kv_monotonic_ms();
    }
    return dir_rc;
}
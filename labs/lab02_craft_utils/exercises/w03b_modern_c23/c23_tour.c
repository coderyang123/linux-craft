#include <stdckdint.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static constexpr size_t CACHE_LINE_SIZE = 64;
static constexpr uint32_t MAGIC_TAG = 0xCAFE'BABEu;

enum DemoStatus : uint8_t
{
    DEMO_OK = 0,
    DEMO_ERR_OVERFLOW = 1,
};

static_assert(sizeof(enum DemoStatus) == 1);
static_assert(MAGIC_TAG == 0xCAFEBABEu);

struct AlignedCounter
{
    alignas(CACHE_LINE_SIZE) uint64_t hits;
    uint64_t misses;
};

static_assert(alignof(struct AlignedCounter) == 64);
static_assert(sizeof(struct AlignedCounter) == 64);

/* 柔性数组成员：一次 malloc 分配固定头部 + 变长载荷 */
typedef struct
{
    uint32_t len;
    char text[];
} packet_t;

[[nodiscard]] static packet_t* packet_create(const char* msg)
{
    if (msg == nullptr)
    {
        return nullptr;
    }
    auto n = strlen(msg);
    if (n > UINT32_MAX)
    {
        return nullptr;
    }
    size_t payload_size = 0;
    size_t total_size = 0;
    if (ckd_add(&payload_size, n, (size_t)1)
        || ckd_add(&total_size, sizeof(packet_t), payload_size))
    {
        return nullptr;
    }
    auto p = (packet_t*)malloc(total_size);
    if (p == nullptr)
    {
        return nullptr;
    }
    p->len = (uint32_t)n;
    memcpy(p->text, msg, payload_size);
    return p;
}

[[nodiscard]] static enum DemoStatus safe_add_i32(int32_t a, int32_t b, int32_t* out)
{
    if (ckd_add(out, a, b))
    {
        return DEMO_ERR_OVERFLOW;
    }
    return DEMO_OK;
}

/* C23 typeof_unqual + 单元素数组复合字面量演示（与 craft_vec 同源） */
static void print_bytes_generic(const void* elem, size_t size)
{
    auto raw = (const uint8_t*)elem;
    printf("  (%zu bytes):", size);
    for (size_t i = 0; i < size; ++i)
    {
        printf(" %02X", raw[i]);
    }
    putchar('\n');
}

#define INSPECT_VALUE(val) \
    print_bytes_generic((typeof_unqual(val)[1]){ (val) }, sizeof(val))

int main()
{
    puts("=== Modern C23 核心特性一站式验证 ===");

    /* 1. 统一零初始化 {} 与 const-preserving strchr */
    struct AlignedCounter ctr = {};
    printf("AlignedCounter: sizeof=%zu, alignof=%zu, hits=%llu\n",
           sizeof(ctr), alignof(struct AlignedCounter), (unsigned long long)ctr.hits);

    const char* kv = "port=8080";
    auto eq = strchr(kv, '='); /* C23 const-preserving strchr 需 glibc 2.43+（Ubuntu 24.04 glibc 2.39 返回 char*） */
    if (eq != nullptr)
    {
        printf("const-preserving strchr 找到键值: \"%s\"\n", eq + 1);
    }

    /* 2. <stdckdint.h> 安全溢出检查 */
    int32_t sum = 0;
    auto st = safe_add_i32(INT32_MAX, 1, &sum);
    printf("ckd_add(INT32_MAX, 1) -> status=%u (1=OVERFLOW)\n", (unsigned)st);

    /* 3. typeof_unqual 泛型宏：同时支持字面量、const 变量和结构体 */
    typedef struct
    {
        int32_t x;
        int32_t y;
    } point_t;
    const point_t pt = {.x = 1, .y = 2};
    printf("INSPECT_VALUE(0x11223344u): ");
    INSPECT_VALUE(0x11223344u);
    printf("INSPECT_VALUE(const point_t): ");
    INSPECT_VALUE(pt);

    /* 4. 柔性数组成员 */
    auto pkt = packet_create("Hello Modern C23");
    if (pkt != nullptr)
    {
        printf("packet(len=%u, text=\"%s\", sizeof(header)=%zu)\n",
               pkt->len, pkt->text, sizeof(packet_t));
        free(pkt);
    }
    return 0;
}
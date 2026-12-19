#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Sanitizers 实战靶场：按命令行参数分别触发 4 类经典 C 缺陷
 * 编译命令：
 *   gcc-14 -std=c23 -Wall -Wextra -pedantic -g -O1 \
 *       -fsanitize=address,undefined -fno-omit-frame-pointer \
 *       bug_zoo.c -o /tmp/bug_zoo
 * 运行示例：
 *   /tmp/bug_zoo ok
 *   /tmp/bug_zoo heap-overflow
 *   /tmp/bug_zoo uaf
 *   /tmp/bug_zoo leak
 *   /tmp/bug_zoo signed-overflow
 */

static void trigger_heap_overflow()
{
    constexpr size_t N = 16;
    char* buf = (char*)malloc(N);
    if (buf == nullptr)
    {
        return;
    }
    memset(buf, 'A', N);
    buf[N] = 'X'; /* BUG: 越界写入第 16 号字节，踩中 ASan 右红区 (0xfa) */
    printf("buf[0]=%c\n", buf[0]);
    free(buf);
}

static void release_int(int* q)
{
    free(q);
}

static void trigger_uaf()
{
    int* p = (int*)malloc(sizeof(int));
    if (p == nullptr)
    {
        return;
    }
    *p = 123;
    /* 模拟真实工程里“A 模块释放了指针，B 模块手里还握着悬垂别名”的跨函数 UAF */
    int* volatile dangling_alias = p;
    release_int(p);
    /* BUG: 释放后继续读取 (Use-After-Free)，ASan Quarantine 标记为 0xfd */
    printf("after free: %d\n", *dangling_alias);
}

static void trigger_leak()
{
    char* forgotten = (char*)malloc(64);
    if (forgotten == nullptr)
    {
        return;
    }
    strcpy(forgotten, "leaked-by-bug-zoo");
    puts(forgotten);
    /* BUG: 故意忘记 free(forgotten)，退出时 LSan 精准报出分配行号 */
}

static int32_t add_signed(int32_t a, int32_t b)
{
    return a + b; /* 当 a == INT32_MAX, b == 1 时触发 UBSan signed integer overflow */
}

static void trigger_signed_overflow()
{
    volatile int32_t a = INT32_MAX;
    volatile int32_t b = 1;
    int32_t res = add_signed(a, b);
    printf("res = %d\n", res);
}

int main(int argc, char* argv[])
{
    if (argc < 2)
    {
        fprintf(stderr, "Usage: %s <ok | heap-overflow | uaf | leak | signed-overflow>\n", argv[0]);
        return 2;
    }

    if (strcmp(argv[1], "ok") == 0)
    {
        puts("[OK] No bug triggered.");
        return 0;
    }
    if (strcmp(argv[1], "heap-overflow") == 0)
    {
        trigger_heap_overflow();
        return 0;
    }
    if (strcmp(argv[1], "uaf") == 0)
    {
        trigger_uaf();
        return 0;
    }
    if (strcmp(argv[1], "leak") == 0)
    {
        trigger_leak();
        return 0;
    }
    if (strcmp(argv[1], "signed-overflow") == 0)
    {
        trigger_signed_overflow();
        return 0;
    }

    fprintf(stderr, "Unknown mode: %s\n", argv[1]);
    return 2;
}
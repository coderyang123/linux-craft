#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static int g_init_var = 42; /* 位于 .data（已初始化非零全局/静态变量） */
static int g_zero_var = 0; /* 位于 .bss（零初始化全局/静态变量） */
static const char* const G_LIT = "rodata-string"; /* 字符串字面量位于 .rodata */

struct LooseLayout
{
    uint8_t a; /* offset 0, 后面补 7 字节填充 */
    uint64_t b; /* offset 8 */
    uint8_t c; /* offset 16, 末尾补 7 字节填充使整体大小为 8 的倍数 */
};

struct CompactLayout
{
    uint64_t b; /* offset 0 */
    uint8_t a; /* offset 8 */
    uint8_t c; /* offset 9, 末尾补 6 字节填充 */
};

int main()
{
    int stack_var = 100;
    int* heap_var = (int*)malloc(sizeof(int));
    if (heap_var == nullptr)
    {
        return 1;
    }
    *heap_var = 200;

    puts("=== 1. 亲眼观察 Linux 进程虚拟地址空间分布（从低地址到高地址） ===");
    printf("代码段 .text   (&main)       : %p\n", (void*)(uintptr_t) & main);
    printf("只读段 .rodata (G_LIT)       : %p\n", (const void*)G_LIT);
    printf("数据段 .data   (&g_init_var) : %p\n", (void*)&g_init_var);
    printf("零值段 .bss    (&g_zero_var) : %p\n", (void*)&g_zero_var);
    printf("堆区   Heap    (heap_var)    : %p\n", (void*)heap_var);
    printf("栈区   Stack   (&stack_var)  : %p\n", (void*)&stack_var);

    free(heap_var);

    puts("\n=== 2. 结构体内存对齐与 Padding 实测 ===");
    printf("struct LooseLayout   : sizeof = %2zu, alignof = %zu | offset(a)=%zu, offset(b)=%zu, offset(c)=%zu\n",
           sizeof(struct LooseLayout),
           alignof(struct LooseLayout),
           offsetof(struct LooseLayout, a),
           offsetof(struct LooseLayout, b),
           offsetof(struct LooseLayout, c));
    printf("struct CompactLayout : sizeof = %2zu, alignof = %zu | offset(b)=%zu, offset(a)=%zu, offset(c)=%zu\n",
           sizeof(struct CompactLayout),
           alignof(struct CompactLayout),
           offsetof(struct CompactLayout, b),
           offsetof(struct CompactLayout, a),
           offsetof(struct CompactLayout, c));
    return 0;
}

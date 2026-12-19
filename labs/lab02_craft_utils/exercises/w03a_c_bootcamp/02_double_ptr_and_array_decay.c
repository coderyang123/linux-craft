#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 错误示范：按值传递一级指针，只修改了形参副本 p，调用方的实参纹丝不动（且会泄漏！） */
static void broken_alloc(char* p, size_t n)
{
    if (n == 0)
    {
        return;
    }
    char* mem = (char*)malloc(n);
    if (mem != nullptr)
    {
        memset(mem, '?', n - 1);
        mem[n - 1] = '\0';
        printf("  [broken_alloc 内部] 局部形参 p 改为 %p（但马上丢弃，这里手动 free 防泄漏）\n",
               (void*)mem);
        p = mem;
        /* 若不 free(p)，这块堆内存将在函数返回后永久泄漏！ */
        free(p);
    }
}

/* 正确示范：传入二级指针 char **out，通过 *out 修改调用方手里的指针变量本身 */
[[nodiscard]] static bool good_alloc(char** out, size_t n)
{
    if (out == nullptr || n == 0)
    {
        return false;
    }
    char* mem = (char*)malloc(n);
    if (mem == nullptr)
    {
        return false;
    }
    memset(mem, 'A', n - 1);
    mem[n - 1] = '\0';
    *out = mem;
    return true;
}

/* 数组作为函数参数时，int arr[] 在编译器眼中完全等价于 int *arr（数组退化！） */
static int sum_array(const int* arr, size_t len)
{
    printf("  [sum_array 内部] sizeof(arr) = %zu（这是指针大小，不是数组大小！）\n",
           sizeof(arr));
    int sum = 0;
    for (size_t i = 0; i < len; ++i)
    {
        sum += arr[i];
    }
    return sum;
}

int main()
{
    puts("=== 1. 一级指针 vs 二级指针 ===");
    char* buf = nullptr;
    printf("调用前 buf = %p (&buf = %p)\n", (void*)buf, (void*)&buf);

    broken_alloc(buf, 8);
    printf("broken_alloc 后 buf = %p（依然是空指针！）\n", (void*)buf);

    if (good_alloc(&buf, 8))
    {
        printf("good_alloc   后 buf = %p, 内容 = \"%s\"\n", (void*)buf, buf);
        free(buf);
        buf = nullptr;
    }

    puts("\n=== 2. 数组退化 (Array Decay) ===");
    int nums[5] = {1, 2, 3, 4, 5};
    size_t count = sizeof(nums) / sizeof(nums[0]);
    printf("[main 内部] sizeof(nums) = %zu, 元素个数 = %zu\n", sizeof(nums), count);
    printf("  &nums[0] = %p, (&nums[0] + 1) = %p (步长 4B = sizeof(int))\n",
           (void*)&nums[0], (void*)(&nums[0] + 1));
    printf("  &nums    = %p, (&nums    + 1) = %p (步长 20B = sizeof(int[5]))\n",
           (void*)&nums, (void*)(&nums + 1));
    printf("  sum = %d\n", sum_array(nums, count));

    puts("\n=== 3. 字符串字面量 (.rodata) vs 栈字符数组 ===");
    const char* lit = "hello"; /* 指向只读段 .rodata，尝试修改会触发 SIGSEGV */
    char writable[] = "hello"; /* 在栈上拷贝了 6 字节：'h','e','l','l','o','\0' */
    writable[0] = 'H';
    printf("lit      = \"%s\" (strlen=%zu, sizeof(lit)=%zu [指针大小])\n",
           lit, strlen(lit), sizeof(lit));
    printf("writable = \"%s\" (strlen=%zu, sizeof(writable)=%zu [含尾部 '\\0'])\n",
           writable, strlen(writable), sizeof(writable));
    return 0;
}
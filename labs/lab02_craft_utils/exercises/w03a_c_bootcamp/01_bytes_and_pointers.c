#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

int main()
{
    puts("=== 1. 小端序 (Little-Endian) 字节视图 ===");
    uint32_t x = 0x12345678u;
    const uint8_t* bytes = (const uint8_t*)&x;
    printf("变量 x 的值 = 0x%08X，首地址 = %p，大小 = %zu 字节\n",
           x, (const void*)&x, sizeof(x));
    for (size_t i = 0; i < sizeof(x); ++i)
    {
        printf("  地址 %p (+%zu) : 0x%02X\n",
               (const void*)(bytes + i), i, bytes[i]);
    }

    puts("\n=== 2. 指针步长 (Pointer Stride): 为什么 p + 1 不是加 1 字节 ===");
    int32_t nums[3] = {10, 20, 30};
    int32_t* p_i32 = &nums[0];
    uint8_t* p_u8 = (uint8_t*)&nums[0];

    printf("p_i32     = %p, p_i32 + 1 = %p (差值 = %td 字节, sizeof(int32_t) = %zu)\n",
           (void*)p_i32,
           (void*)(p_i32 + 1),
           (uint8_t*)(p_i32 + 1) - (uint8_t*)p_i32,
           sizeof(int32_t));
    printf("p_u8      = %p, p_u8  + 1 = %p (差值 = %td 字节, sizeof(uint8_t) = %zu)\n",
           (void*)p_u8,
           (void*)(p_u8 + 1),
           (p_u8 + 1) - p_u8,
           sizeof(uint8_t));

    puts("\n=== 3. const 修饰谁 (从右往左读声明) ===");
    char a = 'A';
    char b = 'B';

    const char* ptr_to_const = &a; /* 指向常量字符的指针：不能通过它改 *ptr，但能改指向 */
    ptr_to_const = &b; /* OK */
    /* *ptr_to_const = 'Z'; */ /* 取消注释试试：编译器会立刻报错！ */

    char* const const_ptr = &a; /* 常量指针：不能改指向，但能改所指内容 */
    *const_ptr = 'X'; /* OK */
    /* const_ptr = &b; */ /* 取消注释试试：编译器会立刻报错！ */

    printf("a = '%c', *ptr_to_const = '%c', *const_ptr = '%c'\n",
           a, *ptr_to_const, *const_ptr);
    return 0;
}

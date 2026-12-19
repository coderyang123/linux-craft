#include <stdio.h>

#include "calc.h"

int main()
{
    int sum = calc_add(3, 4);
    g_zero_buf[0] = (uint8_t)sum;

    /* 连续调用两次 printf，便于用 GDB / objdump 观察 PLT/GOT 的绑定过程 */
    printf("[1st call] banner=%s magic=0x%X sum=%d\n", g_banner, (unsigned)g_magic, sum);
    printf("[2nd call] g_zero_buf[0]=%u\n", (unsigned)g_zero_buf[0]);
    return 0;
}
#include "calc.h"

/* .data: 已初始化非零全局变量 -> 真实占用磁盘文件字节 */
int g_magic = 0x11223344;

/* .bss: 64KB 零初始化全局数组 -> 磁盘占用 0 字节（SHT_NOBITS），运行期按需映射零页 */
uint8_t g_zero_buf[65'536];

/* .rodata: 只读常量数据 */
const char g_banner[] = "craft-elf-lab";

/* static 内部函数 -> 符号表中是小写 t (LOCAL)，对外不可见 */
static int helper_bias(int x)
{
    return x + CALC_SCALE;
}

/* 非 static 全局函数 -> 符号表中是大写 T (GLOBAL)，可被 main.o 链接 */
int calc_add(int a, int b)
{
    return helper_bias(a) + b;
}

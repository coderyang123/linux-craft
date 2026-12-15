#ifndef W04_CALC_H
#define W04_CALC_H

#include <stddef.h>
#include <stdint.h>

/* 头文件常量：必须 static constexpr，保证每个翻译单元内部链接，不触发 multiple definition */
static constexpr int CALC_SCALE = 10;

/* 仅声明外部变量（不分配空间），真实定义在 calc.c 中 */
extern int g_magic;
extern uint8_t g_zero_buf[65'536];
extern const char g_banner[];

/* 全局导出函数声明 */
[[nodiscard]] int calc_add(int a, int b);

#endif /* W04_CALC_H */

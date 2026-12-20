/**
 * @file    serial.h
 * @brief   串口控制台模块接口 (USART1 环形缓冲 + letter-shell + stdio 重定向)
 */
#ifndef __SERIAL_H
#define __SERIAL_H

#include "log_color.h"   /* 提供带颜色/级别的 LOG_* 日志宏, 全工程可用 */
#include <stdint.h>
#include <stdio.h>

/* Ctrl+C (0x03) 标志: ISR 置位, 外部可直接读取或用 Shell_ConsumeCtrlC() 消费 */
extern volatile uint8_t g_ctrl_c_pressed;

/**
 * @brief 命令是否收到退出请求 (Ctrl+C)
 * @note  长时间运行的命令 (如 keytest) 在循环里轮询此宏, 为真时自行清理并 return;
 *        标志由 shell_task 在命令退出后自动清除, 命令本身不必处理。
 *        注意: 命令阻塞期间 shell_task 不会运行, 但串口中断仍在收字节, 所以标志能及时置位。
 */
#define SHELL_ABORTED()   (g_ctrl_c_pressed != 0)

/** @brief 初始化串口控制台与 letter-shell (上电后调用一次) */
void shell_init(void);

/** @brief shell 轮询任务, 在主循环中周期性调用, 处理串口输入 */
void shell_task(void);

/** @brief 读取并清零 Ctrl+C 标志, 供阻塞命令轮询实现中断退出 */
uint8_t Shell_ConsumeCtrlC(void);

/** @brief USART1 接收缓冲满丢弃字节数 / UART 错误次数 */
uint32_t Serial_GetRxOverrunCount(void);
uint32_t Serial_GetUartErrorCount(void);

/* printf 输出函数的原型: GCC 工具链下 syscalls.c 用 __io_putchar 作为弱符号,
 * 这里提供同名强定义完成重定向; 其它工具链回退到 fputc */
#ifndef __GNU__
#define PUTCHAR_PROTOTYPE int __io_putchar(int ch)
#else
#define PUTCHAR_PROTOTYPE int fputc(int ch, FILE *f)
#endif

#endif /* __SERIAL_H */

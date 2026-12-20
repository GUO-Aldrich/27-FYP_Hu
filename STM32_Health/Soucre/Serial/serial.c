/**
 * @file    serial.c
 * @brief   串口控制台模块
 *
 * 功能:
 *   1. USART1 接收: 中断方式把字节写入环形缓冲 (rx_buf), 主循环侧消费;
 *   2. letter-shell: 把环形缓冲的字节喂给 shellHandler, 并提供 shell 的读写回调;
 *   3. newlib stdio 重定向: printf -> USART1 发送, getchar/scanf <- 环形缓冲;
 *   4. Ctrl+C (0x03) 检测: 置位 g_ctrl_c_pressed, 供阻塞式命令轮询以退出。
 *
 * 并发模型: 单生产者 (USART1 ISR 写 rx_head) / 单消费者 (主循环读写 rx_tail),
 *           因此 rx_head/rx_tail 用 volatile 即可, 无需关中断保护。
 *           注意: 缓冲区保留 1 个空槽; 满时丢弃最新字节并累加溢出计数,
 *           避免 head 追上 tail 后 available 回绕为 0。
 */
#include "serial.h"
#include "usart.h"
#include "shell.h"
#include "esp8266.h"
#include <stdio.h>
#include <string.h>

/* ============================ 配置 ============================ */

#define RX_BUF_SIZE     256   /* 接收环形缓冲大小 (必须为 2 的幂, 这里取 256) */
#define SHELL_BUF_SIZE  256   /* letter-shell 内部命令行缓冲大小 */

/* ============================ 模块状态 ============================ */

static uint8_t  rx_buf[RX_BUF_SIZE];        /* 接收环形缓冲 */
static volatile uint16_t rx_head = 0;       /* 写入位置, 仅在 ISR 中更新 */
static volatile uint16_t rx_tail = 0;       /* 读取位置, 仅在主循环中更新 */

static uint8_t  rx_byte = 0;                /* HAL 单字节中断接收的目标缓存 */

static Shell shell;                         /* letter-shell 实例 */
static char  shell_buffer[SHELL_BUF_SIZE];  /* letter-shell 命令行缓冲 */

/* 接收可靠性计数: 缓冲满丢字节 / UART 硬件错误, 可由调试接口读取 */
static volatile uint32_t rx_overrun_count = 0U;
static volatile uint32_t uart_error_count = 0U;

/* Ctrl+C (ASCII 0x03) 标志: ISR 置位, 主循环/阻塞命令可轮询消费 */
volatile uint8_t g_ctrl_c_pressed = 0;

/* ======================== 环形缓冲操作 (内联) ======================== */

/**
 * @brief  当前环形缓冲中待读取的字节数
 * @retval 0 = 空, 正值 = 待读字节数
 * @note   head/tail 均对 RX_BUF_SIZE 取模, 无符号差值即为元素个数
 */
static inline uint16_t serial_rx_available(void)
{
    /* head/tail 都是对 256 取模后的值, 相减必须再取模, 否则跨过 255->0 时会得到
       6 万多 (看起来"有 65k 字节待读"), shell_task 会疯狂空转并喂一堆垃圾给 shell */
    return (uint16_t)((rx_head - rx_tail) & (RX_BUF_SIZE - 1));
}

/**
 * @brief  向环形缓冲写入一个字节 (仅 ISR 调用)
 * @param  b  待写入字节
 * @note   环形缓冲保留 1 个空槽区分“满”和“空”; 满时丢弃最新字节并计数,
 *         不移动主循环维护的 rx_tail, 避免 head 追上 tail 后可用长度回绕为 0。
 */
static inline void serial_rx_push(uint8_t b)
{
    uint16_t next_head = (uint16_t)((rx_head + 1U) & (RX_BUF_SIZE - 1U));

    if (next_head == rx_tail)
    {
        rx_overrun_count++;
        return;
    }

    rx_buf[rx_head] = b;
    rx_head = next_head;
}

/**
 * @brief  从环形缓冲读取一个字节并推进读指针 (仅主循环调用)
 * @retval 读到的字节; 调用前应确保 serial_rx_available() > 0
 */
static inline uint8_t serial_rx_pop(void)
{
    uint16_t tail = rx_tail;
    uint8_t  b = rx_buf[tail];
    rx_tail = (tail + 1) % RX_BUF_SIZE;
    return b;
}

/* ========================== HAL 接收回调 ========================== */

/**
 * @brief  USART1 接收完成处理 (在 HAL_UART_RxCpltCallback 中调用)
 * @note   把收到的字节入环形缓冲; 若是 Ctrl+C 则置位标志; 最后重新开启接收中断
 */
static void uart1_rx_callback(void)
{
    serial_rx_push(rx_byte);

    if (rx_byte == 0x03)
    {
        g_ctrl_c_pressed = 1;
    }

    HAL_UART_Receive_IT(&huart1, &rx_byte, 1);
}

/**
 * @brief  HAL UART 接收完成总回调, 按外设实例分发
 * @param  huart  触发中断的 UART 句柄
 * @note   USART1 -> 控制台/shell; USART2 -> ESP8266
 */
void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART1)
    {
        uart1_rx_callback();
    }
    else if (huart->Instance == USART2)
    {
        ESP_RxCpltCallback();
    }
}

/**
 * @brief  UART 错误恢复回调 (ORE/FE/NE/PE 等)
 * @note   HAL 在 ORE 等阻塞错误后会结束当前接收传输; 若不重新武装单字节
 *         接收中断, 后续串口数据会完全停止。USART2 的协议解析状态由 ESP
 *         模块在主循环上下文中复位, 避免在 ISR 中与解析器共享状态。
 */
void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART1)
    {
        uart_error_count++;
        __HAL_UART_CLEAR_OREFLAG(huart);
        (void)HAL_UART_Receive_IT(huart, &rx_byte, 1);
    }
    else if (huart->Instance == USART2)
    {
        ESP_UartErrorCallback();
    }
}

uint32_t Serial_GetRxOverrunCount(void)
{
    return rx_overrun_count;
}

uint32_t Serial_GetUartErrorCount(void)
{
    return uart_error_count;
}

/* ====================== newlib stdio 重定向 ====================== */

/**
 * @brief  重定向 stdout: printf 等输出经 USART1 发出 (阻塞发送)
 * @note   PUTCHAR_PROTOTYPE 在 serial.h 中定义为 __io_putchar (GCC 下),
 *         覆盖 syscalls.c 中的同名弱符号
 */
PUTCHAR_PROTOTYPE
{
    HAL_UART_Transmit(&huart1, (uint8_t *)&ch, 1, HAL_MAX_DELAY);
    return ch;
}

/**
 * @brief  重定向 stdin: getchar/scanf 等从环形缓冲读取
 * @retval 读到的字节 (低 8 位有效)
 * @note   阻塞式: 缓冲为空时忙等, 直到 ISR 写入新字节
 */
int __io_getchar(void)
{
    while (serial_rx_available() == 0)
    {
    }
    return serial_rx_pop();
}

/* ====================== letter-shell 读写适配 ====================== */

/**
 * @brief  shell 读回调: 从环形缓冲非阻塞地读取最多 len 字节
 * @param  buf  接收缓冲区
 * @param  len  最大读取长度
 * @retval 实际读取的字节数 (0 表示当前无数据)
 */
static signed short shell_read(char *buf, unsigned short len)
{
    unsigned short i = 0;
    while (i < len && serial_rx_available() > 0)
    {
        buf[i++] = serial_rx_pop();
    }
    return i;
}

/**
 * @brief  shell 写回调: 把 shell 输出经 USART1 发出 (阻塞发送)
 * @param  buf  待发送数据
 * @param  len  数据长度
 * @retval 发送长度 (总是 len)
 */
static signed short shell_write(char *buf, unsigned short len)
{
    HAL_UART_Transmit(&huart1, (uint8_t *)buf, len, HAL_MAX_DELAY);
    return len;
}

/* ======================== 初始化与轮询 ======================== */

/**
 * @brief  初始化串口控制台与 letter-shell
 * @note   开启 USART1 接收中断, 注册 shell 读写回调, 初始化 shell 并标记活跃
 */
void shell_init(void)
{
    HAL_UART_Receive_IT(&huart1, &rx_byte, 1);
    shell.read  = shell_read;
    shell.write = shell_write;
    shellInit(&shell, shell_buffer, SHELL_BUF_SIZE);
    shell.status.isActive = 1;
}

/**
 * @brief  shell 轮询任务, 应在主循环中周期性调用
 * @note   把环形缓冲中暂存的字节逐个喂给 shellHandler 处理;
 *         Ctrl+C 字节不交给行编辑器, 而是清掉当前输入行并回显 "^C"
 */
void shell_task(void)
{
    while (serial_rx_available() > 0)
    {
        uint8_t ch = serial_rx_pop();

        if (ch == 0x03)   /* Ctrl+C */
        {
            /* 命令阻塞期间 shell_task 不运行, 所以走到这里说明当前空闲:
               清掉中断里置的退出标志 (避免影响下一条命令), 同时清空未输完的命令行 */
            Shell_ConsumeCtrlC();
            shell.parser.length = 0;
            shell.parser.cursor = 0;

            /* 回显 ^C: 走 shell 的写回调 (HAL_UART_Transmit) 立即发出;
               不用 printf, 因为不带换行时输出会滞留在 stdio 缓冲里 */
            shellWriteString(&shell, "^C");

            /* 再给 shell 喂一个回车: 空命令行时 shellEnter 只输出换行 + 提示符,
               效果等同用户手动敲回车 */
            shellHandler(&shell, '\r');
            continue;
        }

        shellHandler(&shell, ch);
    }
}

/* ========================== Ctrl+C 标志 ========================== */

/**
 * @brief  读取并清零 Ctrl+C 标志 (一次性消费)
 * @retval 1 = 自上次消费后曾按下 Ctrl+C; 0 = 无
 * @note   供长时间运行的阻塞命令轮询, 以实现 Ctrl+C 中断退出
 */
uint8_t Shell_ConsumeCtrlC(void)
{
    uint8_t val = g_ctrl_c_pressed;
    g_ctrl_c_pressed = 0;
    return val;
}
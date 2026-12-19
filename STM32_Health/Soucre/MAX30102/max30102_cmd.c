/**
 * @file    max30102_cmd.c
 * @brief   MAX30102 传感器的 Shell 命令实现 (命令名: max)
 *
 * 子命令: on / off / status / start / stop / help
 * 默认情况下主循环不打印测量结果, 用 `max on` 打开连续打印, `max off` 关闭。
 * 命令通过 SHELL_EXPORT_CMD 宏自动注册到命令表, 无需手动调用。
 */
#include "shell.h"
#include "max30102.h"
#include <stdio.h>
#include <string.h>

/** @brief 打印 max 命令的使用帮助 */
static void print_max_help(void)
{
    printf("Usage: max <cmd>\r\n");
    printf("  on      - Enable continuous print of HR / SpO2 results\r\n");
    printf("  off     - Disable continuous print\r\n");
    printf("  status  - Show print switch, contact state and error counters\r\n");
    printf("  start   - (Re)initialize and start the sensor\r\n");
    printf("  stop    - Stop sampling (power down)\r\n");
}

/**
 * @brief  Shell 命令处理函数: max <subcmd>
 * @param  argc  参数个数 (含命令名本身)
 * @param  argv  参数数组
 * @retval 0 成功, -1 失败
 */
static int cmd_max(int argc, char *argv[])
{
    if (argc < 2)
    {
        print_max_help();
        return -1;
    }

    if (strcmp(argv[1], "on") == 0)
    {
        MAX30102_SetPrintEnabled(true);
        printf("MAX30102: continuous print ON (one line per 4s window)\r\n");
    }
    else if (strcmp(argv[1], "off") == 0)
    {
        MAX30102_SetPrintEnabled(false);
        printf("MAX30102: continuous print OFF\r\n");
    }
    else if (strcmp(argv[1], "status") == 0)
    {
        printf("print   : %s\r\n", MAX30102_IsPrintEnabled() ? "ON" : "OFF");
        printf("contact : %s\r\n", MAX30102_IsContact() ? "yes" : "no");
        printf("fifo ovf: %lu\r\n", (unsigned long)MAX30102_FifoOverflowCount());
        printf("i2c err : %lu\r\n", (unsigned long)MAX30102_I2cErrorCount());
    }
    else if (strcmp(argv[1], "start") == 0)
    {
        if ((MAX30102_Init() == HAL_OK) && (MAX30102_Start() == HAL_OK))
            printf("MAX30102 started\r\n");
        else
        {
            printf("MAX30102 start FAILED (check I2C1 PB6/PB7 & power)\r\n");
            return -1;
        }
    }
    else if (strcmp(argv[1], "stop") == 0)
    {
        MAX30102_Stop();
        printf("MAX30102 stopped\r\n");
    }
    else if (strcmp(argv[1], "help") == 0)
    {
        print_max_help();
    }
    else
    {
        printf("Unknown subcmd: %s\r\n", argv[1]);
        print_max_help();
        return -1;
    }
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 max, cmd_max, MAX30102 HR/SpO2 sensor control);

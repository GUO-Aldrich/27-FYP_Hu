/**
 * @file    dash_cmd.c
 * @brief   仪表盘相关 Shell 命令 (命令名: reboot)
 *
 * 命令通过 SHELL_EXPORT_CMD 宏自动注册, 无需手动调用。
 */
#include "shell.h"
#include "main.h"
#include <stdio.h>

/**
 * @brief Shell 命令: reboot, 软件复位整个单片机
 * @param argc 参数个数 (含命令名本身)
 * @param argv 参数数组 (无参数)
 * @retval 正常不会返回 (复位后从 main 重新开始)
 */
static int cmd_reboot(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    printf("system rebooting ...\r\n");

    /* 等串口把上面的提示发完 (printf 是阻塞发送, 这里再留一点余量), 然后软复位:
       复位后从 main 重新初始化, shell / 传感器 / 界面全部回到上电状态 */
    HAL_Delay(20);
    NVIC_SystemReset();

    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 reboot, cmd_reboot, restart the MCU);

/**
 * @file    aht20_cmd.c
 * @brief   AHT20 传感器的 Shell 命令实现 (命令名: aht20)
 *
 * 子命令: init / read / raw / reset / help
 * 命令通过 SHELL_EXPORT_CMD 宏自动注册到命令表, 无需手动调用。
 */
#include "shell.h"
#include "aht20.h"
#include <stdio.h>
#include <string.h>

/**
 * @brief 打印 aht20 命令的使用帮助
 */
static void print_aht20_help(void)
{
    printf("Usage: aht20 <cmd>\r\n");
    printf("  init    - Initialize AHT20 sensor (I2C2)\r\n");
    printf("  read    - Read temperature and humidity, print result\r\n");
    printf("  raw     - Read raw 20-bit humidity/temperature values\r\n");
    printf("  reset   - Soft reset AHT20 sensor\r\n");
}

/**
 * @brief  Shell 命令处理函数: aht20 <subcmd>
 * @param  argc  参数个数 (含命令名本身)
 * @param  argv  参数数组
 * @retval 0 成功, -1 失败
 */
static int cmd_aht20(int argc, char *argv[])
{
    if (argc < 2)
    {
        print_aht20_help();
        return -1;
    }

    else if (strcmp(argv[1], "init") == 0)
    {
        if (AHT20_Init() == HAL_OK)
            printf("AHT20 init OK\r\n");
        else
        {
            printf("AHT20 init FAILED\r\n");
            return -1;
        }
    }
    else if (strcmp(argv[1], "read") == 0)
    {
        if (AHT20_Print() != HAL_OK) return -1;
    }
    else if (strcmp(argv[1], "raw") == 0)
    {
        AHT20_Data_t data;
        if (AHT20_Read(&data) != HAL_OK || !data.valid)
        {
            printf("AHT20 read failed\r\n");
            return -1;
        }
        printf("raw_humi=%lu raw_temp=%lu\r\n",
               (unsigned long)data.raw_humidity,
               (unsigned long)data.raw_temperature);
    }
    else if (strcmp(argv[1], "reset") == 0)
    {
        if (AHT20_Reset() == HAL_OK)
            printf("AHT20 soft reset OK\r\n");
        else
        {
            printf("AHT20 soft reset FAILED\r\n");
            return -1;
        }
    }
    else
    {
        printf("Unknown subcmd: %s\r\n", argv[1]);
        print_aht20_help();
        return -1;
    }
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 aht20, cmd_aht20, AHT20 sensor control);
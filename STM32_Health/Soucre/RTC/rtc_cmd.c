/**
 * @file    rtc_cmd.c
 * @brief   RTC 的 Shell 命令实现 (命令名: rtc)
 *
 * 子命令:
 *   rtc show                 - 显示当前日期 / 时间 / 星期 / 电池电压
 *   rtc set YYYY MM DD HH mm SS  - 设置日期与时间 (例: rtc set 2026 12 09 18 30 00)
 *   rtc help                 - 显示帮助
 *
 * 命令通过 SHELL_EXPORT_CMD 宏自动注册到命令表, 无需手动调用.
 * 本文件从原 Soucre/Cmd/cmd_sensor.c 移植而来, 归属到 RTC 模块目录下.
 */
#include "shell.h"
#include "rtc_ui.h"
#include "rtc_bare.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/**
 * @brief 打印 rtc 命令的使用帮助
 */
static void print_rtc_help(void)
{
    printf("Usage: rtc <cmd> [arg]\r\n");
    printf("  show                                - Show current RTC time\r\n");
    printf("  set <YYYY> <MM> <DD> <HH> <mm> <SS> - Set RTC date and time\r\n");
    printf("  help                                - Show this help message\r\n");
    printf("Example: rtc set 2026 12 09 18 30 00\r\n");
}

/**
 * @brief  Shell 命令处理函数: rtc <subcmd>
 * @param  argc  参数个数 (含命令名本身)
 * @param  argv  参数数组
 * @retval 0 成功, -1 失败
 */
static int cmd_rtc(int argc, char *argv[])
{
    if (argc < 2)
    {
        print_rtc_help();
        return -1;
    }

    /* rtc help */
    if (strcmp(argv[1], "help") == 0)
    {
        print_rtc_help();
        return 0;
    }

    /* rtc show - 打印当前时间 */
    if (strcmp(argv[1], "show") == 0)
    {
        RTC_PrintTime();
        return 0;
    }

    /* rtc set YYYY MM DD HH mm SS - 设置时间 */
    if (strcmp(argv[1], "set") == 0)
    {
        if (argc < 8)
        {
            printf("Usage: rtc set <YYYY> <MM> <DD> <HH> <mm> <SS>\r\n");
            printf("Example: rtc set 2026 12 09 18 30 00\r\n");
            return -1;
        }

        int year  = atoi(argv[2]);
        int month = atoi(argv[3]);
        int day   = atoi(argv[4]);
        int hour  = atoi(argv[5]);
        int min   = atoi(argv[6]);
        int sec   = atoi(argv[7]);

        /* 参数合法性校验 (rtc_set_* 内部也有限幅, 这里先给出明确提示) */
        if (year < 2000 || year > 2099)   { printf("Error: year must be 2000~2099\r\n");  return -1; }
        if (month < 1 || month > 12)      { printf("Error: month must be 1~12\r\n");       return -1; }
        if (day < 1 || day > 31)          { printf("Error: day must be 1~31\r\n");         return -1; }
        if (hour < 0 || hour > 23)        { printf("Error: hour must be 0~23\r\n");        return -1; }
        if (min < 0 || min > 59)          { printf("Error: minute must be 0~59\r\n");      return -1; }
        if (sec < 0 || sec > 59)          { printf("Error: second must be 0~59\r\n");      return -1; }

        /* RTC_SetTime 原子写计数器并标记已配置, 掉电后由 VBAT 保持 */
        RTC_SetTime((uint8_t)(year - 2000), (uint8_t)month, (uint8_t)day,
                    (uint8_t)hour, (uint8_t)min, (uint8_t)sec);

        /* 回读校验: 底层对超出当月天数的 day 会钳制到月末 (如 2/30 -> 2/28),
           这里检测到实际写入值与输入不一致时给出明确提示, 不再静默变化 */
        uint8_t ry, rmo, rd, rw, rh, rm, rs;
        rtc_get_datetime_bare(&ry, &rmo, &rd, &rw, &rh, &rm, &rs);
        if ((int)rd != day || (int)rmo != month || (int)(ry + 2000) != year)
        {
            printf("Warn: %04d-%02d-%02d is invalid, clamped to %04d-%02d-%02d\r\n",
                   year, month, day, 2000 + ry, rmo, rd);
        }

        printf("RTC set to: %04d-%02d-%02d %02d:%02d:%02d\r\n",
               year, month, day, hour, min, sec);
        printf("Verifying... ");
        RTC_PrintTime();   /* 回读验证 */
        return 0;
    }

    printf("Unknown subcmd: %s\r\n", argv[1]);
    print_rtc_help();
    return -1;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 rtc, cmd_rtc, RTC time read/set);
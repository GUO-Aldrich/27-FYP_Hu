/**
 * @file    alarm_cmd.c
 * @brief   报警输出 (LED / 蜂鸣器) 的 Shell 调试命令 (命令名: alarm)
 *
 * 子命令:
 *   red   on|off|toggle    — 红灯独立控制
 *   yellow on|off|toggle   — 黄灯独立控制
 *   beep  on|off|toggle    — 蜂鸣器独立控制
 *   beep  <ms>             — 蜂鸣器鸣叫指定毫秒 (阻塞, Ctrl+C 可中断)
 *   all   on|off           — 三个输出一起开/关
 *   status                 — 读 GPIO 打印当前电平状态
 *   help                   — 打印帮助
 *
 * 硬件极性: LED 低电平亮 (共阳), BEEP 高电平响。命令内部已做正确映射,
 *            用户只需关心"逻辑 ON/OFF", 不用管电平极性。
 */
#include "shell.h"
#include "alarm.h"
#include "serial.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_alarm_help(void)
{
    printf("Usage: alarm <subcmd> [arg]\r\n");
    printf("  red   on|off|toggle    Red LED\r\n");
    printf("  yellow on|off|toggle   Yellow LED\r\n");
    printf("  beep  on|off|toggle    Buzzer on/off/toggle\r\n");
    printf("  beep  <ms>             Buzzer beep for N ms (blocking, Ctrl+C to abort)\r\n");
    printf("  all   on|off           Set all three outputs together\r\n");
    printf("  status                 Show current GPIO levels of all outputs\r\n");
    printf("  help                   Show this help\r\n");
}

/**
 * @brief 解析 "on / off / toggle" 子参数, 执行对应动作
 * @retval true  解析成功
 *         false 参数不匹配, 调用方应打印帮助
 */
static bool do_on_off_toggle(const char *arg, void (*on_fn)(void),
                             void (*off_fn)(void), void (*toggle_fn)(void))
{
    if (strcmp(arg, "on") == 0)         { on_fn();    return true; }
    else if (strcmp(arg, "off") == 0)  { off_fn();   return true; }
    else if (strcmp(arg, "toggle") == 0){ toggle_fn();return true; }
    return false;
}

static int cmd_alarm(int argc, char *argv[])
{
    if (argc < 2)
    {
        print_alarm_help();
        return -1;
    }

    /* ---- red ---- */
    if (strcmp(argv[1], "red") == 0)
    {
        if (argc < 3) { printf("alarm red: need on|off|toggle\r\n"); return -1; }
        if (!do_on_off_toggle(argv[2], LED_Red_On, LED_Red_Off, LED_Red_Toggle))
        {
            printf("Unknown arg: %s\r\n", argv[2]);
            print_alarm_help();
            return -1;
        }
        return 0;
    }

    /* ---- yellow ---- */
    if (strcmp(argv[1], "yellow") == 0)
    {
        if (argc < 3) { printf("alarm yellow: need on|off|toggle\r\n"); return -1; }
        if (!do_on_off_toggle(argv[2], LED_Yellow_On, LED_Yellow_Off, LED_Yellow_Toggle))
        {
            printf("Unknown arg: %s\r\n", argv[2]);
            print_alarm_help();
            return -1;
        }
        return 0;
    }

    /* ---- beep ---- */
    if (strcmp(argv[1], "beep") == 0)
    {
        if (argc < 3) { printf("alarm beep: need on|off|toggle or <ms>\r\n"); return -1; }

        /* 数字参数 → 阻塞鸣叫指定毫秒 */
        char *endptr;
        long ms = strtol(argv[2], &endptr, 10);
        if (endptr != argv[2] && *endptr == '\0' && ms > 0)
        {
            BEEP_On();
            uint32_t start = HAL_GetTick();
            while ((HAL_GetTick() - start) < (uint32_t)ms)
            {
                if (SHELL_ABORTED())
                {
                    BEEP_Off();
                    printf("\r\n[alarm] beep aborted by Ctrl+C\r\n");
                    return -1;
                }
            }
            BEEP_Off();
            return 0;
        }

        if (!do_on_off_toggle(argv[2], BEEP_On, BEEP_Off, BEEP_Toggle))
        {
            printf("Unknown arg: %s\r\n", argv[2]);
            print_alarm_help();
            return -1;
        }
        return 0;
    }

    /* ---- all ---- */
    if (strcmp(argv[1], "all") == 0)
    {
        if (argc < 3) { printf("alarm all: need on|off\r\n"); return -1; }
        if (strcmp(argv[2], "on") == 0)         Alarm_Set(1, 1, 1);
        else if (strcmp(argv[2], "off") == 0)   Alarm_Stop();
        else
        {
            printf("Unknown arg: %s\r\n", argv[2]);
            print_alarm_help();
            return -1;
        }
        return 0;
    }

    /* ---- status ---- */
    if (strcmp(argv[1], "status") == 0)
    {
        GPIO_PinState r    = HAL_GPIO_ReadPin(LED_RED_GPIO_Port,    LED_RED_Pin);
        GPIO_PinState y    = HAL_GPIO_ReadPin(LED_YELLOW_GPIO_Port, LED_YELLOW_Pin);
        GPIO_PinState beep = HAL_GPIO_ReadPin(BEEP_GPIO_Port,       BEEP_Pin);

        /* LED: low=亮; BEEP: high=响 */
        printf("RED    : %s (pin=%s)\r\n",
               (r == GPIO_PIN_RESET)    ? "ON " : "OFF",
               (r == GPIO_PIN_RESET)    ? "LOW"  : "HIGH");
        printf("YELLOW : %s (pin=%s)\r\n",
               (y == GPIO_PIN_RESET)    ? "ON " : "OFF",
               (y == GPIO_PIN_RESET)    ? "LOW"  : "HIGH");
        printf("BEEP   : %s (pin=%s)\r\n",
               (beep == GPIO_PIN_SET)   ? "ON " : "OFF",
               (beep == GPIO_PIN_SET)   ? "HIGH" : "LOW");
        return 0;
    }

    /* ---- help ---- */
    if (strcmp(argv[1], "help") == 0)
    {
        print_alarm_help();
        return 0;
    }

    printf("Unknown subcmd: %s\r\n", argv[1]);
    print_alarm_help();
    return -1;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 alarm, cmd_alarm, LED / buzzer debug control);
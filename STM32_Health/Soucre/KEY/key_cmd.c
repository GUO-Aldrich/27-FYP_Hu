/**
 * @file    key_cmd.c
 * @brief   板载按键的 Shell 命令实现 (命令名: keytest)
 *
 * 进入按键测试模式: 实时打印 KEY_A/KEY_B/KEY_C 的状态变化,
 * 按下时联动 LED 与蜂鸣器; 按 Ctrl+C 或 30s 超时自动退出。
 * 命令通过 SHELL_EXPORT_CMD 宏自动注册到命令表, 无需手动调用。
 */
#include "shell.h"
#include "key.h"
#include "usart.h"
#include "alarm.h"
#include "serial.h"      /* SHELL_ABORTED() / g_ctrl_c_pressed */
#include <stdio.h>
#include <string.h>
#include "stm32f1xx.h"

/**
 * @brief 蜂鸣器响指定时长后关闭 (单位 ms)
 * @note  用可打断的忙等代替 HAL_Delay: 长按提示音最长 500ms,
 *        期间按 Ctrl+C 也能立刻停下, 不会出现"命令退了蜂鸣器还在响"
 */
static void key_beep_once(uint32_t ms)
{
    BEEP_On();
    uint32_t start = HAL_GetTick();
    while ((HAL_GetTick() - start) < ms && !SHELL_ABORTED())
    {
    }
    BEEP_Off();
}

/**
 * @brief 打印单个按键的当前状态 (调试输出)
 */
static void print_key_info(Key_ID_t key, Key_State_t state)
{
    const char *name[] = {"KEY_A (PB3)", "KEY_B (PB0)", "KEY_C (PB1)"};
    const char *s = (state == KEY_PRESS) ? "PRESS" :
                    (state == KEY_LONG_PRESS) ? "LONG_PRESS" : "RELEASE";
    printf("  [%s] -> %s\r\n", name[key], s);
}

/**
 * @brief  Shell 命令: keytest
 * @note   阻塞运行: 循环扫描按键并打印状态变化, 直到串口收到任意字符或超时 30s
 * @retval 0 正常退出
 */
static int cmd_keytest(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    /* 进入测试前清零按键状态, 避免上一次运行被中断时残留的
     * KEY_LONG_PRESS 等状态在本次启动时被误报出来 */
    Key_Init();

    printf("\r\n===== Key Test Mode =====\r\n");
    printf("Press KEY_A (PB3), KEY_B (PB0), KEY_C (PB1)\r\n");
    printf("Press Ctrl+C to exit\r\n");
    printf("=========================\r\n");

    Key_State_t last_state[KEY_NUM];
    for (int i = 0; i < KEY_NUM; i++)
    {
        last_state[i] = KEY_RELEASE;
    }

    uint32_t start_tick = HAL_GetTick();

    while (1)
    {
        Key_Scan();

        for (int i = 0; i < KEY_NUM; i++)
        {
            Key_State_t cur = Key_GetState((Key_ID_t)i);

            if (cur != last_state[i])
            {
                print_key_info((Key_ID_t)i, cur);

                if (cur == KEY_PRESS)
                {
                    /* 短按: 不同按键触发不同 LED + 蜂鸣反馈 */
                    if ((Key_ID_t)i == KEY_A)
                    {
                        LED_Red_Toggle();
                        key_beep_once(100);
                    }
                    else if ((Key_ID_t)i == KEY_B)
                    {
                        LED_Yellow_Toggle();
                        key_beep_once(100);
                    }
                    else if ((Key_ID_t)i == KEY_C)
                    {
                        LED_Red_Toggle();
                        LED_Yellow_Toggle();
                        key_beep_once(200);
                    }
                }
                else if (cur == KEY_LONG_PRESS)
                {
                    /* 长按: 长鸣 + 提示 */
                    key_beep_once(500);
                    printf("  >>> Long press detected!\r\n");
                }

                last_state[i] = cur;
            }
        }

        /* Ctrl+C: 立即退出 (标志由串口中断置位, 命令返回后由 shell_task 清除) */
        if (SHELL_ABORTED())
        {
            printf("\r\n[keytest] aborted by Ctrl+C\r\n");
            break;
        }

        /* 30s 超时自动退出 */
        if (HAL_GetTick() - start_tick > 30000)
        {
            printf("\r\n[keytest] timeout (30s), exit\r\n");
            break;
        }

        HAL_Delay(10);
    }

    printf("=========================\r\n\r\n");
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 keytest, cmd_keytest, Test physical buttons on board);
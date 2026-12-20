/**
 * @file    adc_cmd.c
 * @brief   ADC 采样 + NTC 温度 + 电池电压 的 Shell 调试命令 (命令名: adc)
 *
 * 子命令:
 *   read        — 立即扫描一次, 打印两个通道的全部数据
 *   loop [n]    — 连续扫描打印 n 次 (默认 20), 每 500ms 一次; Ctrl+C 可中断
 *   ntc         — 只打印 NTC 相关值 (原始 / 电压 / 电阻 / 温度)
 *   bat         — 只打印电池相关值 (原始 / 分压电压 / 真实电压 / 充电状态)
 *   help        — 打印帮助
 */
#include "shell.h"
#include "alarm.h"
#include "serial.h"
#include "fixed_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_adc_help(void)
{
    printf("Usage: adc <subcmd> [arg]\r\n");
    printf("  read        Single-shot scan, print all channels\r\n");
    printf("  loop [n]    Scan n times (default 20, 500ms interval), Ctrl+C to abort\r\n");
    printf("  ntc         Print NTC only (raw / V / R / T)\r\n");
    printf("  bat         Print battery only (raw / Vdiv / Vbat / charging)\r\n");
    printf("  help        Show this help\r\n");
}

/**
 * @brief 扫描一次并打印完整报告
 * @param prefix  每行前置字符串 (loop 时放序号 "  #3: ")
 */
static void adc_dump(const char *prefix)
{
    ADC_Scan();

    uint16_t raw_t  = ADC_GetTempRaw();
    uint16_t raw_b  = ADC_GetBatRaw();
    fx_parts_t v_t   = fx_parts(fx_roundf(ADC_GetTempVoltage(), 1000U), 1000U);
    fx_parts_t v_b   = fx_parts(fx_roundf(ADC_GetBatVoltage(), 1000U), 1000U);
    fx_parts_t v_bat = fx_parts(fx_roundf(Battery_GetVoltage(), 1000U), 1000U);
    int32_t r_ntc    = fx_roundf(NTC_GetResistance(), 1U);
    fx_parts_t t_ntc = fx_parts(fx_roundf(NTC_GetTemperature(), 100U), 100U);

    printf("%s---- NTC (PA6) ----\r\n", prefix);
    printf("%s  raw   : %u / 4095\r\n", prefix, (unsigned)raw_t);
    printf("%s  V_adc : %lu.%03lu V\r\n", prefix,
           (unsigned long)v_t.whole, (unsigned long)v_t.fraction);
    printf("%s  R_ntc : %ld ohm\r\n", prefix, (long)r_ntc);
    printf("%s  T_ntc : %s%lu.%02lu C\r\n", prefix,
           t_ntc.negative ? "-" : "",
           (unsigned long)t_ntc.whole, (unsigned long)t_ntc.fraction);

    printf("%s---- BAT (PA4) ----\r\n", prefix);
    printf("%s  raw   : %u / 4095\r\n", prefix, (unsigned)raw_b);
    printf("%s  V_adc : %lu.%03lu V (divider midpoint)\r\n", prefix,
           (unsigned long)v_b.whole, (unsigned long)v_b.fraction);
    printf("%s  V_bat : %lu.%03lu V (real battery voltage)\r\n", prefix,
           (unsigned long)v_bat.whole, (unsigned long)v_bat.fraction);
    printf("%s  charg : %s\r\n", prefix, Battery_IsCharging() ? "YES" : "no");
}

static int cmd_adc(int argc, char *argv[])
{
    if (argc < 2)
    {
        print_adc_help();
        return -1;
    }

    /* ---- read ---- */
    if (strcmp(argv[1], "read") == 0)
    {
        adc_dump("");
        return 0;
    }

    /* ---- loop ---- */
    if (strcmp(argv[1], "loop") == 0)
    {
        uint16_t count = 20U;
        if (argc >= 3)
        {
            char *endptr;
            long v = strtol(argv[2], &endptr, 10);
            if (endptr != argv[2] && *endptr == '\0' && v > 0)
                count = (uint16_t)v;
            else
            {
                printf("adc loop: n must be positive integer, got '%s'\r\n", argv[2]);
                return -1;
            }
        }

        printf("ADC loop: %u iterations, Ctrl+C to abort\r\n", (unsigned)count);
        for (uint16_t i = 1; i <= count; i++)
        {
            if (SHELL_ABORTED())
            {
                printf("\r\n[adc] loop aborted at %u / %u\r\n", (unsigned)i, (unsigned)count);
                return -1;
            }
            char prefix[16];
            snprintf(prefix, sizeof(prefix), "  #%u: ", (unsigned)i);
            adc_dump(prefix);
            HAL_Delay(500);
        }
        printf("ADC loop done (%u samples)\r\n", (unsigned)count);
        return 0;
    }

    /* ---- ntc ---- */
    if (strcmp(argv[1], "ntc") == 0)
    {
        fx_parts_t volt;
        fx_parts_t temp;
        int32_t resistance;

        ADC_Scan();
        volt = fx_parts(fx_roundf(ADC_GetTempVoltage(), 1000U), 1000U);
        temp = fx_parts(fx_roundf(NTC_GetTemperature(), 100U), 100U);
        resistance = fx_roundf(NTC_GetResistance(), 1U);

        printf("NTC (PA6): raw=%u  V=%lu.%03luV  R=%ldohm  T=%s%lu.%02luC\r\n",
               (unsigned)ADC_GetTempRaw(),
               (unsigned long)volt.whole, (unsigned long)volt.fraction,
               (long)resistance,
               temp.negative ? "-" : "",
               (unsigned long)temp.whole, (unsigned long)temp.fraction);
        return 0;
    }

    /* ---- bat ---- */
    if (strcmp(argv[1], "bat") == 0)
    {
        fx_parts_t vdiv;
        fx_parts_t vbat;

        ADC_Scan();
        vdiv = fx_parts(fx_roundf(ADC_GetBatVoltage(), 1000U), 1000U);
        vbat = fx_parts(fx_roundf(Battery_GetVoltage(), 1000U), 1000U);

        printf("BAT (PA4): raw=%u  Vdiv=%lu.%03luV  Vbat=%lu.%03luV  charge=%s\r\n",
               (unsigned)ADC_GetBatRaw(),
               (unsigned long)vdiv.whole, (unsigned long)vdiv.fraction,
               (unsigned long)vbat.whole, (unsigned long)vbat.fraction,
               Battery_IsCharging() ? "YES" : "no");
        return 0;
    }

    /* ---- help ---- */
    if (strcmp(argv[1], "help") == 0)
    {
        print_adc_help();
        return 0;
    }

    printf("Unknown subcmd: %s\r\n", argv[1]);
    print_adc_help();
    return -1;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 adc, cmd_adc, ADC / NTC / battery debug commands);
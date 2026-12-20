/**
 * @file    sysinfo.c
 * @brief   系统信息页面实现 (320x240 横屏, 像素风 HUD)
 *
 * 芯片信息来源 (STM32F1xx 固定地址 / HAL API):
 *   - UID (96-bit)      : 0x1FFFF7E8
 *   - Flash 大小 (KB)   : 0x1FFFF7E0  (16-bit 半字)
 *   - SRAM 大小 (KB)    : 根据 Flash 大小推断 (F103xB = 20KB, F103xE = 64KB)
 *   - Device ID         : DBGMCU_GetDEVID()
 *   - SystemCoreClock   : system_stm32f1xx.c 全局变量
 *   - Uptime            : HAL_GetTick()
 *
 * 屏幕坐标系: main.c 中 LCD_SetRotation(1), 有效分辨率 320x240。
 * 字体: 6x8 ASCII, size=2 时为 12x16。
 */
#include "sysinfo.h"
#include "st7789v.h"
#include "shell.h"
#include <stdio.h>
#include <string.h>

/* ======================== 颜色主题 (RGB565) ======================== */

#define SYS_BG          0x08C4U  /* #081B24 深空蓝底 */
#define SYS_PANEL       0x0926U  /* #0C2630 卡片底色 */
#define SYS_LINE        0x1A0AU  /* #1C4250 边框/分隔线 */
#define SYS_CYAN        0x273FU  /* #27E6FF 主青: LCD/SPI */
#define SYS_GREEN       0x47F1U  /* #45FF8A 运行绿: I2C/运行时间 */
#define SYS_AMBER       0xFE07U  /* #FFC23B 琥珀: ADC/容量 */
#define SYS_PINK        0xFA6FU  /* #FF4D7D 按键粉 */
#define SYS_VIOLET      0xB47FU  /* #B58CFF 输出紫 */
#define SYS_BLUE        0x4D3FU  /* #4DA6FF 串口蓝 */
#define SYS_WHITE       0xEFDFU  /* #E8FBFF 主文字 */
#define SYS_MUTED       0x7CF5U  /* #7F9FAB 次要文字 */

/* ======================== 芯片只读宏 ======================== */

#define STM32_UID_WORD0  (*(__IO uint32_t *)0x1FFFF7E8UL)
#define STM32_UID_WORD1  (*(__IO uint32_t *)0x1FFFF7ECUL)
#define STM32_UID_WORD2  (*(__IO uint32_t *)0x1FFFF7F0UL)
#define STM32_FLASH_SIZE (*(__IO uint16_t *)0x1FFFF7E0UL)

/** 根据 Flash 大小推断 SRAM (F103xB=128KB→20KB, F103xE=512KB→64KB) */
static uint16_t get_sram_kb(void)
{
    uint16_t flash = STM32_FLASH_SIZE;
    if (flash >= 512U)  return 64U;
    if (flash >= 256U)  return 48U;
    if (flash >= 128U)  return 20U;
    if (flash >= 64U)   return 20U;
    return 10U;
}

/* ======================== 布局常量 (320x240 横屏) ======================== */

#define SCR_W               320U
#define SCR_H               240U

#define CHIP_X              5U
#define CHIP_Y              22U
#define CHIP_W              126U
#define CHIP_H              112U

#define RUN_X               5U
#define RUN_Y               138U
#define RUN_W               126U
#define RUN_H               78U

#define IO_X                135U
#define IO_Y                22U
#define IO_W                180U
#define IO_H                194U

#define IO_GRID_X           141U
#define IO_COL2_X           225U
#define IO_GRID_Y           43U
#define IO_ROW_H            15U
#define IO_TEXT_DY          3U

#define FOOTER_LINE_Y       220U
#define FOOTER_TEXT_Y       225U

#define TIME_VALUE_X        11U
#define TIME_VALUE_Y        153U
#define TIME_W              96U
#define TIME_H              16U

#define DAY_LABEL_X         85U
#define DAY_VALUE_X         107U
#define DAY_Y               143U
#define DAY_W               18U

#define TICK_VALUE_X        57U
#define TICK_Y              176U
#define TICK_W              60U

#define SEC_VALUE_X         113U
#define SEC_Y               190U
#define SEC_W               12U

#define BAR_X               33U
#define BAR_Y               191U
#define BAR_W               76U
#define BAR_H               4U
#define BAR_IN_X            (BAR_X + 1U)
#define BAR_IN_Y            (BAR_Y + 1U)
#define BAR_IN_W            (BAR_W - 2U)
#define BAR_IN_H            (BAR_H - 2U)

/* ======================== IO 表数据 ======================== */

typedef struct
{
    const char *pin;
    const char *func;
    uint16_t    color;
} sys_pin_t;

/* 说明: 屏驱字库把 '_' 码位做成了箭头图形, 因此屏上功能名用空格分隔;
 * 完整下划线名称仍保留在串口打印和数据字典中。 */
static const sys_pin_t pin_left[11] =
{
    { "PA1",  "LCD DC",   SYS_CYAN   },
    { "PA3",  "U2 RX",    SYS_BLUE   },
    { "PA5",  "SPI SCK",  SYS_CYAN   },
    { "PA7",  "SPI MOSI", SYS_CYAN   },
    { "PA9",  "U1 TX",    SYS_BLUE   },
    { "PA12", "BEEP",     SYS_VIOLET },
    { "PB1",  "KEY C",    SYS_PINK   },
    { "PB6",  "I2C1 SCL", SYS_GREEN  },
    { "PB8",  "LED R",    SYS_VIOLET },
    { "PB10", "I2C2 SCL", SYS_GREEN  },
    { "PC13", "LED RUN",  SYS_VIOLET },
};

static const sys_pin_t pin_right[11] =
{
    { "PA2",     "U2 TX",    SYS_BLUE  },
    { "PA4",     "ADC BAT",  SYS_AMBER },
    { "PA6",     "ADC TEMP", SYS_AMBER },
    { "PA8",     "LCD RST",  SYS_CYAN  },
    { "PA10",    "U1 RX",    SYS_BLUE  },
    { "PB0",     "KEY B",    SYS_PINK  },
    { "PB3",     "KEY A",    SYS_PINK  },
    { "PB7",     "I2C1 SDA", SYS_GREEN },
    { "PB9",     "LED Y",    SYS_VIOLET},
    { "PB11",    "I2C2 SDA", SYS_GREEN },
    { "PA13/14", "SWD",      SYS_MUTED },
};

/* ======================== 刷新缓存 ======================== */

static uint32_t last_refresh_sec = 0xFFFFFFFFUL;

/* ======================== 工具函数 ======================== */

static void format_uptime(char *buf, size_t bufsz, uint32_t tick)
{
    uint32_t total_s = tick / 1000U;
    uint32_t d = total_s / 86400U;
    uint32_t h = (total_s % 86400U) / 3600U;
    uint32_t m = (total_s % 3600U) / 60U;
    uint32_t s = total_s % 60U;
    snprintf(buf, bufsz, "%03ud %02uh %02um %02us",
             (unsigned)d, (unsigned)h, (unsigned)m, (unsigned)s);
}

static void draw_panel(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       uint16_t accent)
{
    LCD_DrawFillRect(x, y, w, h, SYS_PANEL);
    LCD_DrawRect(x, y, w, h, SYS_LINE);

    /* 左上 / 右下 HUD 角标 */
    LCD_DrawHLine(x, y, 8U, accent);
    LCD_DrawVLine(x, y, 8U, accent);

    LCD_DrawHLine((uint16_t)(x + w - 8U), (uint16_t)(y + h - 1U), 8U, accent);
    LCD_DrawVLine((uint16_t)(x + w - 1U), (uint16_t)(y + h - 8U), 8U, accent);
}

static void draw_key_hint(uint16_t x, char key, const char *name)
{
    LCD_DrawFillRect(x, FOOTER_TEXT_Y - 1U, 11U, 10U, SYS_PANEL);
    LCD_DrawRect(x, FOOTER_TEXT_Y - 1U, 11U, 10U, SYS_LINE);
    LCD_WriteChar((uint16_t)(x + 2U), FOOTER_TEXT_Y, key,
                  SYS_CYAN, SYS_PANEL, 1U);
    LCD_WriteString((uint16_t)(x + 13U), FOOTER_TEXT_Y, name,
                    SYS_MUTED, SYS_BG, 1U);
}

/* ======================== 顶部 / 底部 ======================== */

static void draw_header(void)
{
    LCD_DrawFillRect(0U, 0U, SCR_W, 18U, SYS_PANEL);
    LCD_DrawHLine(0U, 18U, SCR_W, SYS_LINE);
    LCD_DrawHLine(0U, 18U, 72U, SYS_CYAN);

    /* 三格像素 Logo */
    LCD_DrawFillRect(6U, 8U, 2U, 5U, SYS_CYAN);
    LCD_DrawFillRect(9U, 4U, 2U, 9U, SYS_GREEN);
    LCD_DrawFillRect(12U, 6U, 2U, 7U, SYS_CYAN);

    LCD_WriteString(18U, 5U, "SYS/INFO", SYS_WHITE, SYS_PANEL, 1U);

    LCD_DrawFillRect(266U, 7U, 3U, 3U, SYS_GREEN);
    LCD_WriteString(273U, 5U, "RUN", SYS_GREEN, SYS_PANEL, 1U);
    LCD_WriteString(297U, 5U, "4/4", SYS_MUTED, SYS_PANEL, 1U);
}

static void draw_footer(void)
{
    LCD_DrawHLine(0U, FOOTER_LINE_Y, SCR_W, SYS_LINE);
    LCD_DrawHLine(0U, (uint16_t)(FOOTER_LINE_Y - 1U), 74U, SYS_CYAN);
    LCD_DrawHLine(0U, FOOTER_LINE_Y, 74U, SYS_CYAN);

    draw_key_hint(50U, 'B', "NEXT");
    draw_key_hint(5U,  'C', "PREV");
    LCD_DrawFillRect(262U, 228U, 11U, 3U, SYS_LINE);
    LCD_DrawFillRect(276U, 228U, 11U, 3U, SYS_LINE);
    LCD_DrawFillRect(290U, 228U, 11U, 3U, SYS_LINE);
    LCD_DrawFillRect(304U, 228U, 11U, 3U, SYS_CYAN);
}

/* ======================== 芯片信息卡 ======================== */

static void draw_chip_card(uint16_t flash_kb, uint16_t sram_kb,
                           uint32_t dev_id)
{
    char val[20];

    draw_panel(CHIP_X, CHIP_Y, CHIP_W, CHIP_H, SYS_CYAN);

    LCD_WriteString(11U, 27U, "CHIP INFO", SYS_CYAN, SYS_PANEL, 1U);
    LCD_WriteString(89U, 27U, "LQFP48", SYS_MUTED, SYS_PANEL, 1U);

    /* STM32 + 放大的 F103CB */
    LCD_WriteString(11U, 45U, "STM32", SYS_MUTED, SYS_PANEL, 1U);
    LCD_WriteString(44U, 37U, "F103CB", SYS_WHITE, SYS_PANEL, 2U);

    LCD_DrawHLine(11U, 55U, 114U, SYS_LINE);

    LCD_WriteString(11U, 60U, "FLASH", SYS_MUTED, SYS_PANEL, 1U);
    snprintf(val, sizeof(val), "%uK", (unsigned)flash_kb);
    LCD_WriteString(43U, 60U, val, SYS_AMBER, SYS_PANEL, 1U);

    LCD_WriteString(69U, 60U, "SRAM", SYS_MUTED, SYS_PANEL, 1U);
    snprintf(val, sizeof(val), "%uK", (unsigned)sram_kb);
    LCD_WriteString(101U, 60U, val, SYS_AMBER, SYS_PANEL, 1U);

    LCD_WriteString(11U, 70U, "CLK", SYS_MUTED, SYS_PANEL, 1U);
    snprintf(val, sizeof(val), "%luM",
             (unsigned long)(SystemCoreClock / 1000000UL));
    LCD_WriteString(43U, 70U, val, SYS_AMBER, SYS_PANEL, 1U);

    LCD_WriteString(69U, 70U, "ID", SYS_MUTED, SYS_PANEL, 1U);
    snprintf(val, sizeof(val), "0X%03lX", (unsigned long)dev_id);
    LCD_WriteString(85U, 70U, val, SYS_AMBER, SYS_PANEL, 1U);

    LCD_WriteString(11U, 84U, "UID 96-BIT", SYS_MUTED, SYS_PANEL, 1U);

    snprintf(val, sizeof(val), "%08lX",
             (unsigned long)STM32_UID_WORD2);
    LCD_WriteString(11U, 95U, "W2", SYS_MUTED, SYS_PANEL, 1U);
    LCD_WriteString(26U, 95U, val, SYS_CYAN, SYS_PANEL, 1U);

    snprintf(val, sizeof(val), "%08lX",
             (unsigned long)STM32_UID_WORD1);
    LCD_WriteString(11U, 105U, "W1", SYS_MUTED, SYS_PANEL, 1U);
    LCD_WriteString(26U, 105U, val, SYS_CYAN, SYS_PANEL, 1U);

    snprintf(val, sizeof(val), "%08lX",
             (unsigned long)STM32_UID_WORD0);
    LCD_WriteString(11U, 115U, "W0", SYS_MUTED, SYS_PANEL, 1U);
    LCD_WriteString(26U, 115U, val, SYS_CYAN, SYS_PANEL, 1U);
}

/* ======================== 运行时间卡静态框架 ======================== */

static void draw_runtime_frame(void)
{
    draw_panel(RUN_X, RUN_Y, RUN_W, RUN_H, SYS_GREEN);

    LCD_WriteString(11U, 143U, "RUNTIME", SYS_GREEN, SYS_PANEL, 1U);
    LCD_WriteString(DAY_LABEL_X, DAY_Y, "DAY", SYS_MUTED, SYS_PANEL, 1U);

    LCD_WriteString(11U, TICK_Y, "TICK MS", SYS_MUTED, SYS_PANEL, 1U);

    LCD_WriteString(11U, SEC_Y, "SEC", SYS_MUTED, SYS_PANEL, 1U);
    LCD_DrawRect(BAR_X, BAR_Y, BAR_W, BAR_H, SYS_LINE);
    LCD_DrawFillRect(BAR_IN_X, BAR_IN_Y, BAR_IN_W, BAR_IN_H, SYS_BG);

    LCD_WriteString(11U, 203U, "SINCE SYSTEM RESET",
                    SYS_MUTED, SYS_PANEL, 1U);
}

/* ======================== IO 映射面板 ======================== */

static void draw_pin_column(uint16_t col_x, const sys_pin_t *pins)
{
    uint16_t i;

    for (i = 0U; i < 11U; i++)
    {
        uint16_t text_y = (uint16_t)(IO_GRID_Y + IO_TEXT_DY + i * IO_ROW_H);
        uint16_t pin_x  = (uint16_t)(col_x + 6U);
        uint16_t func_x = (uint16_t)(col_x + 33U);

        LCD_DrawFillRect(col_x, (uint16_t)(text_y + 2U), 3U, 3U,
                         pins[i].color);

        LCD_WriteString(pin_x, text_y, pins[i].pin,
                        SYS_WHITE, SYS_PANEL, 1U);

        /* PA13/14 比普通 4 字符引脚名宽, 功能名紧跟其后 */
        if (strlen(pins[i].pin) > 4U)
        {
            func_x = (uint16_t)(pin_x +
                                (uint16_t)strlen(pins[i].pin) * 6U + 3U);
        }

        LCD_WriteString(func_x, text_y, pins[i].func,
                        pins[i].color, SYS_PANEL, 1U);
    }
}

static void draw_io_panel(void)
{
    uint16_t i;

    draw_panel(IO_X, IO_Y, IO_W, IO_H, SYS_CYAN);

    LCD_WriteString(142U, 28U, "I/O MAP", SYS_CYAN, SYS_PANEL, 1U);
    LCD_WriteString(219U, 28U, "21 PINS + 2 SWD",
                    SYS_MUTED, SYS_PANEL, 1U);

    LCD_DrawHLine(141U, 40U, 168U, SYS_LINE);

    /* 每行底部分隔线 */
    for (i = 0U; i < 11U; i++)
    {
        uint16_t line_y = (uint16_t)(IO_GRID_Y + 14U + i * IO_ROW_H);
        LCD_DrawHLine(IO_GRID_X, line_y, 168U, SYS_LINE);
    }

    draw_pin_column(IO_GRID_X, pin_left);
    draw_pin_column(IO_COL2_X, pin_right);
}

/* ======================== 动态数值局部刷新 ======================== */

static void draw_runtime_values(uint32_t now)
{
    char buf[16];
    uint32_t total_s = now / 1000U;
    uint32_t days    = total_s / 86400U;
    uint32_t hours   = (total_s % 86400U) / 3600U;
    uint32_t minutes = (total_s % 3600U) / 60U;
    uint32_t seconds = total_s % 60U;
    uint16_t bar_w;

    /* 天数 */
    LCD_DrawFillRect(DAY_VALUE_X, DAY_Y, DAY_W, 8U, SYS_PANEL);
    snprintf(buf, sizeof(buf), "%03lu", (unsigned long)days);
    LCD_WriteString(DAY_VALUE_X, DAY_Y, buf, SYS_WHITE, SYS_PANEL, 1U);

    /* HH:MM:SS, size=2, 固定 8 字符 = 96x16 */
    LCD_DrawFillRect(TIME_VALUE_X, TIME_VALUE_Y, TIME_W, TIME_H, SYS_PANEL);
    snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
             (unsigned long)hours,
             (unsigned long)minutes,
             (unsigned long)seconds);
    LCD_WriteString(TIME_VALUE_X, TIME_VALUE_Y, buf,
                    SYS_GREEN, SYS_PANEL, 2U);

    /* 毫秒 tick: 固定 10 位, 避免数字长度变化产生残影 */
    LCD_DrawFillRect(TICK_VALUE_X, TICK_Y, TICK_W, 8U, SYS_PANEL);
    snprintf(buf, sizeof(buf), "%010lu", (unsigned long)now);
    LCD_WriteString(TICK_VALUE_X, TICK_Y, buf,
                    SYS_CYAN, SYS_PANEL, 1U);

    /* 秒进度条: 先清空条内区域, 再按 0~59 秒填充 */
    LCD_DrawFillRect(BAR_IN_X, BAR_IN_Y, BAR_IN_W, BAR_IN_H, SYS_BG);
    bar_w = (uint16_t)((uint32_t)BAR_IN_W * seconds / 59U);
    if (bar_w > 0U)
    {
        LCD_DrawFillRect(BAR_IN_X, BAR_IN_Y, bar_w, BAR_IN_H, SYS_GREEN);
    }

    LCD_DrawFillRect(SEC_VALUE_X, SEC_Y, SEC_W, 8U, SYS_PANEL);
    snprintf(buf, sizeof(buf), "%02lu", (unsigned long)seconds);
    LCD_WriteString(SEC_VALUE_X, SEC_Y, buf,
                    SYS_MUTED, SYS_PANEL, 1U);
}

/* ======================== LCD 页面入口 ======================== */

void SysUI_Init(void)
{
    uint16_t flash_kb = STM32_FLASH_SIZE;
    uint16_t sram_kb  = get_sram_kb();
    uint32_t dev_id   = (uint32_t)DBGMCU->IDCODE & 0xFFFU;

    LCD_Clear(SYS_BG);

    draw_header();
    draw_chip_card(flash_kb, sram_kb, dev_id);
    draw_runtime_frame();
    draw_io_panel();
    draw_footer();

    last_refresh_sec = 0xFFFFFFFFUL;
    SysUI_Update();
}

void SysUI_Update(void)
{
    uint32_t now = HAL_GetTick();
    uint32_t sec = now / 1000U;

    if (sec == last_refresh_sec)
    {
        return;
    }

    last_refresh_sec = sec;
    draw_runtime_values(now);
}

/* ======================== 串口打印 ======================== */

void SysUI_PrintSerial(void)
{
    uint16_t flash_kb = STM32_FLASH_SIZE;
    uint16_t sram_kb  = get_sram_kb();
    uint32_t dev_id   = (uint32_t)DBGMCU->IDCODE & 0xFFFU;

    char uid_hex[40];
    snprintf(uid_hex, sizeof(uid_hex),
             "0x%08lX%08lX%08lX",
             (unsigned long)STM32_UID_WORD2,
             (unsigned long)STM32_UID_WORD1,
             (unsigned long)STM32_UID_WORD0);

    char uptime[20];
    format_uptime(uptime, sizeof(uptime), HAL_GetTick());

    printf("===== STM32 SYSTEM INFO =====\r\n");
    printf("Chip    : STM32F103xB (ARM Cortex-M3)\r\n");
    printf("DevID   : 0x%03lX (0x411=STM32F103xB)\r\n", (unsigned long)dev_id);
    printf("UID     : %s\r\n", uid_hex);
    printf("Flash   : %u KB (internal program ROM)\r\n", (unsigned)flash_kb);
    printf("SRAM    : %u KB\r\n", (unsigned)sram_kb);
    printf("Freq    : %lu MHz (SystemCoreClock=%lu)\r\n",
           (unsigned long)(SystemCoreClock / 1000000UL),
           (unsigned long)SystemCoreClock);
    printf("Uptime  : %s\r\n", uptime);
    printf("SysTick : %lu ms ticks\r\n", (unsigned long)HAL_GetTick());
    printf("\r\n");
    printf("Peripherals used:\r\n");
    printf("  GPIO  ADC1  I2C1  I2C2  SPI1  USART1  USART2  RTC  DMA1\r\n");
    printf("\r\n");
    printf("Pin map:\r\n");
    printf("  PA1  LCD_DC       | PA2  USART2_TX\r\n");
    printf("  PA3  USART2_RX    | PA4  ADC_BAT\r\n");
    printf("  PA5  SPI1_SCK     | PA6  ADC_TEMP\r\n");
    printf("  PA7  SPI1_MOSI    | PA8  LCD_RST\r\n");
    printf("  PA9  USART1_TX    | PA10 USART1_RX\r\n");
    printf("  PA12 BEEP         |\r\n");
    printf("  PB0  KEY_B        | PB1  KEY_C\r\n");
    printf("  PB3  KEY_A        | PB6  I2C1_SCL (MAX30102)\r\n");
    printf("  PB7  I2C1_SDA     | PB8  LED_RED\r\n");
    printf("  PB9  LED_YELLOW   | PB10 I2C2_SCL (AHT20)\r\n");
    printf("  PB11 I2C2_SDA     | PC13 LED_RUN\r\n");
    printf("==============================\r\n");
}
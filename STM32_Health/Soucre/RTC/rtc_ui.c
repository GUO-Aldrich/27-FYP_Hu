/**
 * @file    rtc_ui.c
 * @brief   RTC 时钟页: 数字仪表轨布局 + HH:MM:SS 翻页动画
 *
 * 页面结构 (320x240 横屏):
 *   - 顶栏: RTC/CLOCK 标识、WiFi、电池、页码 1/4;
 *   - 左侧主卡: 大号 HH:MM + 秒数 (均带翻页动画)、日期/星期、年内日/ISO 周、秒进度;
 *   - 右侧 TODAY 卡: 当天时间进度、周数、年内日、周末标记;
 *   - 底部天气横幅: 室外温度/天气码/湿度风速/更新时间, 以及室内温湿度;
 *     电池百分比保留在顶栏状态组件中;
 *   - 底栏: B(NEXT)/C(PREV) 按键提示与 4 页指示。
 *
 * HH:MM 与两位秒数共用同一套局部裁剪翻页任务; 秒进度条不做翻页, 直接按秒刷新。
 * 动画按 HAL_GetTick() 非阻塞推进。
 */
#include "rtc_ui.h"
#include "rtc_bare.h"
#include "st7789v.h"
#include "dashboard.h"
#include "esp8266.h"
#include "aht20.h"
#include "alarm.h"
#include "fixed_util.h"
#include "stm32f1xx_hal.h"
#include <stdio.h>
#include <string.h>

/* 星期缩写 (RTC 编码: 0=周日) */
static const char *weekday_names[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};

/* ======================== 主题色 (RGB565) ======================== */

#define CLK_BG          0x08C4U  /* #081B24 */
#define CLK_PANEL       0x0926U  /* #0C2630 */
#define CLK_INNER       0x00A3U  /* #07151B */
#define CLK_LINE        0x1A0AU  /* #1C4250 */
#define CLK_AMBER       0xFE07U  /* #FFC23B 时钟主色 */
#define CLK_CYAN        0x273FU  /* #27E6FF 日历/环境辅助色 */
#define CLK_BLUE        0x4D3FU  /* #4DA6FF 天气横幅主色 */
#define CLK_GREEN       0x47F1U  /* #45FF8A */
#define CLK_PINK        0xFA6FU  /* #FF4D7D */
#define CLK_WHITE       0xEFDFU  /* #E8FBFF */
#define CLK_MUTED       0x7CF5U  /* #7F9FAB */
#define CLK_CLOUD       0xAE5AU  /* #AECAD6 像素云 */

/* ======================== 布局常量 ======================== */

#define SCR_W           320U

#define TIME_X          11U
#define TIME_Y          42U
#define HM_SIZE         4U       /* HH:MM: 5 字符, 每字 24x32 */
#define HM_CHAR_W       (6U * HM_SIZE)
#define HM_CHAR_H       (8U * HM_SIZE)
#define HM_CHAR_COUNT   5U

#define SEC_LABEL_X     140U
#define SEC_VALUE_X     140U
#define SEC_VALUE_Y     54U
#define SEC_SIZE        3U
#define SEC_CHAR_W      (6U * SEC_SIZE)  /* 18px */
#define SEC_CHAR_H      (8U * SEC_SIZE)  /* 24px */
#define SEC_CHAR_COUNT  2U

#define DATE_X          11U
#define DATE_Y          92U
#define WEEKDAY_X       139U

#define META_X          11U
#define META_Y          118U

#define SEC_BAR_X       11U
#define SEC_BAR_Y       133U
#define SEC_BAR_W       193U

#define TODAY_X         213U
#define TODAY_W         102U
#define TODAY_INNER_R   309U

#define DAY_BAR_X       219U
#define DAY_BAR_Y       57U
#define DAY_BAR_W       90U
#define DAY_BAR_H       8U

/* 底部天气横幅 */
#define WX_PANEL_Y      154U
#define WX_CONTENT_X    10U
#define WX_CONTENT_Y    169U
#define WX_ICON_X       12U
#define WX_ICON_Y       171U
#define WX_TEMP_X       51U
#define WX_TEMP_Y       173U
#define WX_LABEL_Y      194U
#define WX_METRIC_R     166U
#define WX_DIVIDER_1_X  171U
#define WX_DIVIDER_2_X  244U
#define IN_TEMP_X       181U
#define IN_HUM_X        249U

/* 公共电池组件的清除区宽 46px; x=246 时清除区到 291, 与 x=297 的页码保持间隔 */
#define BAT_STATUS_X    246U
#define STATUS_Y        5U

#define FOOTER_LINE_Y   220U
#define FOOTER_TEXT_Y   225U

/* ---- 翻页动画参数 ---- */
#define FLIP_FRAMES     7U
#define FLIP_DELAY_MS   14U
/* HH:MM 中实际变化的是 4 个数字位, 再加秒的 2 位; 5+2 留一格余量 */
#define MAX_FLIPS       (HM_CHAR_COUNT + SEC_CHAR_COUNT)

/* ---- 电池 / 环境采样 ---- */
#define BATTERY_FULL_V              4.2f
#define BATTERY_EMPTY_V             3.2f
#define BATTERY_REFRESH_PERIOD_MS   2000U
#define ENV_REFRESH_PERIOD_MS       5000U

/* ------------------------------------------------------------------ */
/*  内部状态                                                            */
/* ------------------------------------------------------------------ */

typedef struct
{
    uint16_t x;
    uint16_t y;
    char old_ch;
    char new_ch;
    uint8_t size;          /* 该字符的字体放大倍数 */
    uint16_t color;        /* 该组数字的颜色 (HH:MM 白, 秒 amber) */
    char *cache_char;      /* 动画完成后回写对应的缓存字符 */
} FlipTask;

static FlipTask flip_tasks[MAX_FLIPS];
static uint8_t  flip_task_count;
static uint8_t  flip_active = 0;
static uint8_t  flip_cur_step = 0;
static uint32_t flip_last_tick = 0;

static char cache_hm[HM_CHAR_COUNT + 1U] = "";
static char cache_ss[SEC_CHAR_COUNT + 1U] = "";
static uint8_t cache_bar_sec = 0xFFU;  /* 秒进度条当前显示值 */
static char cache_date[11] = "";       /* YYYY-MM-DD */
static uint8_t cache_day_pct = 0xFFU;

static char cache_temp[8] = "";
static char cache_humidity[8] = "";
static uint32_t cache_wx_version = 0xFFFFFFFFU;

static uint32_t last_bat_tick = 0;
static uint32_t last_env_tick = 0;
static uint8_t  drawn_bat_pct = 0xFFU;
static uint8_t  drawn_charging = 0xFFU;
static uint8_t  drawn_wifi_state = 0xFFU;
static uint8_t  first_run = 1;

/* ------------------------------------------------------------------ */
/*  日期计算                                                            */
/* ------------------------------------------------------------------ */

static uint8_t clk_is_leap(uint16_t year)
{
    return (uint8_t)(((year % 4U == 0U) && (year % 100U != 0U)) ||
                     (year % 400U == 0U));
}

static uint16_t clk_days_in_year(uint16_t year)
{
    return clk_is_leap(year) ? 366U : 365U;
}

static uint8_t clk_days_in_month(uint16_t year, uint8_t month)
{
    static const uint8_t days[12] = {
        31U, 28U, 31U, 30U, 31U, 30U,
        31U, 31U, 30U, 31U, 30U, 31U
    };

    if (month == 2U && clk_is_leap(year))
    {
        return 29U;
    }
    if (month >= 1U && month <= 12U)
    {
        return days[month - 1U];
    }
    return 30U;
}

static uint16_t clk_day_of_year(uint16_t year, uint8_t month, uint8_t day)
{
    uint16_t total = day;
    uint8_t m;

    for (m = 1U; m < month; m++)
    {
        total = (uint16_t)(total + clk_days_in_month(year, m));
    }
    return total;
}

/**
 * @brief 计算 ISO-8601 周数 (周一为一周开始, 第 1 周包含当年第一个周四)
 * @param rtc_weekday RTC 编码: 0=周日, 1=周一 ... 6=周六
 */
static uint8_t clk_iso_week(uint16_t year, uint8_t month, uint8_t day,
                            uint8_t rtc_weekday)
{
    uint16_t doy = clk_day_of_year(year, month, day);
    uint8_t iso_weekday = (rtc_weekday == 0U) ? 7U : rtc_weekday;
    int thursday_ordinal = (int)doy + (4 - (int)iso_weekday);
    uint16_t iso_year = year;

    /* 周四落在上一年 */
    if (thursday_ordinal <= 0)
    {
        iso_year--;
        thursday_ordinal += (int)clk_days_in_year(iso_year);
    }
    /* 周四落在下一年 */
    else if ((uint16_t)thursday_ordinal > clk_days_in_year(year))
    {
        thursday_ordinal -= (int)clk_days_in_year(year);
        iso_year++;
    }

    (void)iso_year;
    return (uint8_t)(((thursday_ordinal - 1) / 7) + 1);
}

static uint8_t clk_day_percent(uint8_t hh, uint8_t mm, uint8_t ss)
{
    uint32_t seconds = (uint32_t)hh * 3600U + (uint32_t)mm * 60U + ss;
    return (uint8_t)((seconds * 100U) / 86400U);
}

/* ------------------------------------------------------------------ */
/*  串口 / 时间设置接口 (保持不变)                                       */
/* ------------------------------------------------------------------ */

void RTC_PrintTime(void)
{
    uint8_t h, m, s, y, mo, d, w;
    rtc_get_datetime_bare(&y, &mo, &d, &w, &h, &m, &s);

    ADC_Scan();
    float vbat = Battery_GetVoltage();
    fx_parts_t bat = fx_parts(fx_roundf(vbat, 100U), 100U);

    printf("[RTC] %04d-%02d-%02d %s %02d:%02d:%02d  BAT: %lu.%02luV\r\n",
           2000 + y, mo, d, weekday_names[w], h, m, s,
           (unsigned long)bat.whole, (unsigned long)bat.fraction);
}

void RTC_SetTime(uint8_t year, uint8_t month, uint8_t day,
                 uint8_t hours, uint8_t minutes, uint8_t seconds)
{
    rtc_set_datetime_bare(year, month, day, hours, minutes, seconds);

    HAL_PWR_EnableBkUpAccess();
    BKP->DR1 = RTC_CONFIGURED_MAGIC;
}

/* 1970-01-01 到 RTC epoch(2000-01-01) 的秒数。 */
#define RTC_UNIX_2000_EPOCH_SEC  946684800LL

static uint8_t rtc_ui_is_leap(int year)
{
    return (((year % 4) == 0) && ((year % 100) != 0)) ||
           ((year % 400) == 0);
}

static uint8_t rtc_ui_days_in_month(int year, uint8_t month)
{
    static const uint8_t days[] =
        {31U, 28U, 31U, 30U, 31U, 30U, 31U, 31U, 30U, 31U, 30U, 31U};

    if ((month == 2U) && (rtc_ui_is_leap(year) != 0U))
    {
        return 29U;
    }
    return days[(month > 0U) && (month <= 12U) ? (month - 1U) : 0U];
}

/** @brief 公历日期转成 1970-01-01 起的天数（Howard Hinnant days_from_civil）。 */
static int32_t rtc_ui_days_from_civil(int year, int month, int day)
{
    int y = year - (month <= 2);
    int era = ((y >= 0) ? y : (y - 399)) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (month + ((month > 2) ? -3 : 9)) + 2) / 5 + day - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int32_t)((int64_t)era * 146097LL + doe - 719468LL);
}

uint8_t RTC_SetUnixTimeWithOffset(uint32_t unix_utc, int32_t offset_seconds)
{
    int64_t local_seconds = (int64_t)unix_utc + (int64_t)offset_seconds;
    uint32_t since_2000;
    uint32_t days;
    uint32_t seconds_of_day;
    int year = 2000;
    uint8_t month = 1U;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;

    /* RTC 年份偏移只有 0~99；同时挡住时区偏移导致的 2000 年以前时间。 */
    if ((local_seconds < RTC_UNIX_2000_EPOCH_SEC) ||
        (local_seconds >= 4102444800LL)) /* 2100-01-01 00:00:00 UTC */
    {
        return RTC_SET_TIME_OUT_OF_RANGE;
    }

    since_2000 = (uint32_t)(local_seconds - RTC_UNIX_2000_EPOCH_SEC);
    days = since_2000 / 86400U;
    seconds_of_day = since_2000 % 86400U;

    hour = (uint8_t)(seconds_of_day / 3600U);
    minute = (uint8_t)((seconds_of_day % 3600U) / 60U);
    second = (uint8_t)(seconds_of_day % 60U);

    while (days >= (uint32_t)(rtc_ui_is_leap(year) ? 366 : 365))
    {
        days -= (uint32_t)(rtc_ui_is_leap(year) ? 366 : 365);
        year++;
    }

    while (days >= (uint32_t)rtc_ui_days_in_month(year, month))
    {
        days -= rtc_ui_days_in_month(year, month);
        month++;
    }
    day = (uint8_t)(days + 1U);

    if ((year < 2000) || (year > 2099) ||
        (month < 1U) || (month > 12U) ||
        (day < 1U) || (day > rtc_ui_days_in_month(year, month)))
    {
        return RTC_SET_TIME_BAD_VALUE;
    }

    RTC_SetTime((uint8_t)(year - 2000), month, day, hour, minute, second);
    return RTC_SET_TIME_OK;
}

uint8_t RTC_SetUtcCalendarWithOffset(uint16_t year, uint8_t month, uint8_t day,
                                     uint8_t hour, uint8_t minute, uint8_t second,
                                     int32_t offset_seconds)
{
    int32_t days_from_1970;
    int64_t unix_utc;

    if ((year < 1970U) || (year > 2099U) ||
        (month < 1U) || (month > 12U) ||
        (day < 1U) || (day > rtc_ui_days_in_month((int)year, month)) ||
        (hour > 23U) || (minute > 59U) || (second > 59U))
    {
        return RTC_SET_TIME_BAD_VALUE;
    }

    days_from_1970 = rtc_ui_days_from_civil((int)year, (int)month, (int)day);
    unix_utc = (int64_t)days_from_1970 * 86400LL +
               (int64_t)hour * 3600LL +
               (int64_t)minute * 60LL +
               second;

    if ((unix_utc < 0LL) || (unix_utc > (int64_t)UINT32_MAX))
    {
        return RTC_SET_TIME_OUT_OF_RANGE;
    }

    return RTC_SetUnixTimeWithOffset((uint32_t)unix_utc, offset_seconds);
}

/* ------------------------------------------------------------------ */
/*  电池与顶栏状态                                                      */
/* ------------------------------------------------------------------ */

static uint8_t RTC_Battery_Percent(void)
{
    /* 只换算最近一次 ADC_Scan() 结果; 页面扫描过渡会重复进入 Init,
       不能在每次条带重绘时重复推进充电确认计数器。 */
    float vbat = Battery_GetVoltage();
    float pct = (vbat - BATTERY_EMPTY_V) /
                (BATTERY_FULL_V - BATTERY_EMPTY_V) * 100.0f;

    if (pct > 100.0f) pct = 100.0f;
    if (pct < 0.0f)   pct = 0.0f;
    return (uint8_t)pct;
}

static void RTC_LCD_DrawBattery(uint8_t percent)
{
    Dashboard_DrawBatteryAt(BAT_STATUS_X, STATUS_Y, percent,
                            Battery_IsCharging(), CLK_MUTED, CLK_PANEL);
}

static void RTC_LCD_DrawWifi(uint8_t state)
{
    const char *text;
    uint16_t color;

    if (state == ESP_WIFI_CONNECTED)
    {
        text = "WIFI OK";
        color = CLK_GREEN;
    }
    else if (state == ESP_WIFI_CONNECTING)
    {
        text = "WIFI...";
        color = CLK_AMBER;
    }
    else
    {
        text = "WIFI --";
        color = CLK_MUTED;
    }

    /* 信号柱 + 7 字符文本; 文本结束于 236, 与 x=246 的电池框保留间隔 */
    LCD_DrawFillRect(181U, (uint16_t)(STATUS_Y - 1U), 57U, 10U, CLK_PANEL);
    LCD_DrawFillRect(183U, 9U, 2U, 3U, color);
    LCD_DrawFillRect(186U, 7U, 2U, 5U, color);
    LCD_DrawFillRect(189U, 5U, 2U, 7U, color);
    LCD_WriteString(195U, STATUS_Y, text, color, CLK_PANEL, 1U);
}

/* ------------------------------------------------------------------ */
/*  绘制小工具                                                          */
/* ------------------------------------------------------------------ */

static void clk_draw_hud_panel(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                               uint16_t accent)
{
    LCD_DrawFillRect(x, y, w, h, CLK_PANEL);
    LCD_DrawRect(x, y, w, h, CLK_LINE);

    LCD_DrawHLine(x, y, 8U, accent);
    LCD_DrawVLine(x, y, 8U, accent);
    LCD_DrawHLine((uint16_t)(x + w - 8U), (uint16_t)(y + h - 1U), 8U, accent);
    LCD_DrawVLine((uint16_t)(x + w - 1U), (uint16_t)(y + h - 8U), 8U, accent);
}

static uint16_t clk_right_x(uint16_t right_edge, const char *s)
{
    return (uint16_t)(right_edge - (uint16_t)strlen(s) * 6U);
}

static void clk_right_text(uint16_t right_edge, uint16_t y, uint16_t clear_w,
                           const char *s, uint16_t color)
{
    LCD_DrawFillRect((uint16_t)(right_edge - clear_w),
                     (uint16_t)(y - 1U), clear_w, 10U, CLK_PANEL);
    LCD_WriteString(clk_right_x(right_edge, s), y, s,
                    color, CLK_PANEL, 1U);
}

static void clk_draw_key_hint(uint16_t x, char key, const char *name,
                              uint8_t active)
{
    uint16_t border = active ? CLK_AMBER : CLK_LINE;
    uint16_t key_color = active ? CLK_AMBER : CLK_MUTED;

    LCD_DrawFillRect(x, 224U, 11U, 10U, CLK_PANEL);
    LCD_DrawRect(x, 224U, 11U, 10U, border);
    LCD_WriteChar((uint16_t)(x + 2U), FOOTER_TEXT_Y, key,
                  key_color, CLK_PANEL, 1U);
    LCD_WriteString((uint16_t)(x + 13U), FOOTER_TEXT_Y, name,
                    CLK_MUTED, CLK_BG, 1U);
}

/* ------------------------------------------------------------------ */
/*  静态框架                                                            */
/* ------------------------------------------------------------------ */

static void clk_draw_header(void)
{
    LCD_DrawFillRect(0U, 0U, SCR_W, 18U, CLK_PANEL);
    LCD_DrawHLine(0U, 18U, SCR_W, CLK_LINE);
    LCD_DrawHLine(0U, 18U, 72U, CLK_AMBER);

    /* 方形仪表时钟图标 */
    LCD_DrawRect(6U, 4U, 10U, 10U, CLK_AMBER);
    LCD_DrawVLine(11U, 6U, 4U, CLK_AMBER);
    LCD_DrawHLine(11U, 9U, 3U, CLK_AMBER);

    LCD_WriteString(22U, 5U, "RTC/CLOCK", CLK_WHITE, CLK_PANEL, 1U);
    LCD_WriteString(297U, 5U, "1/4", CLK_MUTED, CLK_PANEL, 1U);
}

static void clk_draw_footer(void)
{
    LCD_DrawHLine(0U, FOOTER_LINE_Y, SCR_W, CLK_LINE);
    LCD_DrawHLine(0U, (uint16_t)(FOOTER_LINE_Y - 1U), 74U, CLK_AMBER);
    LCD_DrawHLine(0U, FOOTER_LINE_Y, 74U, CLK_AMBER);

    clk_draw_key_hint(50U, 'B', "NEXT", 1U);
    clk_draw_key_hint(5U,  'C', "PREV", 0U);

    LCD_DrawFillRect(262U, 228U, 11U, 3U, CLK_AMBER);
    LCD_DrawFillRect(276U, 228U, 11U, 3U, CLK_LINE);
    LCD_DrawFillRect(290U, 228U, 11U, 3U, CLK_LINE);
    LCD_DrawFillRect(304U, 228U, 11U, 3U, CLK_LINE);
}

static void clk_draw_static_frame(void)
{
    /* ---- 左侧时间主卡 ---- */
    clk_draw_hud_panel(5U, 22U, 205U, 126U, CLK_AMBER);
    LCD_WriteString(11U, 28U, "LOCAL TIME", CLK_AMBER, CLK_PANEL, 1U);
    LCD_WriteString(clk_right_x(204U, "RTC 24H"), 28U, "RTC 24H",
                    CLK_MUTED, CLK_PANEL, 1U);

    LCD_WriteString(SEC_LABEL_X, 44U, "SEC", CLK_MUTED, CLK_PANEL, 1U);

    LCD_DrawHLine(11U, 84U, 193U, CLK_LINE);

    /* ---- 右侧 TODAY 卡 ---- */
    clk_draw_hud_panel(TODAY_X, 22U, TODAY_W, 126U, CLK_CYAN);
    LCD_WriteString(219U, 28U, "TODAY", CLK_CYAN, CLK_PANEL, 1U);
    LCD_WriteString(219U, 42U, "DAY ELAPSED", CLK_MUTED, CLK_PANEL, 1U);

    LCD_DrawFillRect(DAY_BAR_X, DAY_BAR_Y, DAY_BAR_W, DAY_BAR_H, CLK_INNER);
    LCD_WriteString(219U, 70U, "00", CLK_MUTED, CLK_PANEL, 1U);
    LCD_WriteString(clk_right_x(TODAY_INNER_R, "24H"), 70U, "24H",
                    CLK_MUTED, CLK_PANEL, 1U);

    LCD_DrawHLine(219U, 86U, 90U, CLK_LINE);
    LCD_WriteString(219U, 95U, "WEEK NO", CLK_MUTED, CLK_PANEL, 1U);
    LCD_WriteString(219U, 110U, "YEAR DAY", CLK_MUTED, CLK_PANEL, 1U);
    LCD_DrawHLine(219U, 126U, 90U, CLK_LINE);
    LCD_WriteString(219U, 135U, "WEEKEND", CLK_MUTED, CLK_PANEL, 1U);

    /* ---- 底部天气横幅: 左室外, 右室内传感器; 电池保留在顶栏 ---- */
    clk_draw_hud_panel(5U, WX_PANEL_Y, 310U, 60U, CLK_BLUE);
    LCD_WriteString(11U, 160U, "OUTDOOR WEATHER", CLK_BLUE, CLK_PANEL, 1U);

    LCD_DrawVLine(WX_DIVIDER_1_X, 169U, 39U, CLK_LINE);
    LCD_DrawVLine(WX_DIVIDER_2_X, 169U, 39U, CLK_LINE);

    LCD_WriteString(IN_TEMP_X, 172U, "IN TEMP", CLK_MUTED, CLK_PANEL, 1U);
    LCD_WriteString(IN_HUM_X, 172U, "HUMIDITY", CLK_MUTED, CLK_PANEL, 1U);
    LCD_WriteString(IN_TEMP_X, 202U, "AHT20", CLK_MUTED, CLK_PANEL, 1U);
    LCD_WriteString(IN_HUM_X, 202U, "REL HUM", CLK_MUTED, CLK_PANEL, 1U);
}

/* ------------------------------------------------------------------ */
/*  动态字段绘制                                                         */
/* ------------------------------------------------------------------ */

static void clk_render_hm(const char *hm)
{
    LCD_DrawFillRect(TIME_X, TIME_Y,
                     (uint16_t)(HM_CHAR_W * HM_CHAR_COUNT), HM_CHAR_H,
                     CLK_PANEL);
    LCD_WriteString(TIME_X, TIME_Y, hm, CLK_WHITE, CLK_PANEL, HM_SIZE);
    strncpy(cache_hm, hm, sizeof(cache_hm) - 1U);
    cache_hm[sizeof(cache_hm) - 1U] = '\0';
}

static void clk_render_second_digits(const char *sec_text)
{
    LCD_DrawFillRect(138U, 52U, 43U, 27U, CLK_PANEL);
    LCD_WriteString(SEC_VALUE_X, SEC_VALUE_Y, sec_text,
                    CLK_AMBER, CLK_PANEL, SEC_SIZE);

    strncpy(cache_ss, sec_text, sizeof(cache_ss) - 1U);
    cache_ss[sizeof(cache_ss) - 1U] = '\0';
}

static void clk_render_second_bar(uint8_t seconds)
{
    uint8_t i;
    uint16_t fill_w;

    /* 秒进度条: 每次先清槽, 再画填充和刻度 */
    LCD_DrawFillRect(SEC_BAR_X, SEC_BAR_Y, SEC_BAR_W, 4U, CLK_INNER);
    fill_w = (uint16_t)((SEC_BAR_W * seconds) / 60U);
    if (fill_w > 0U)
    {
        LCD_DrawFillRect(SEC_BAR_X, SEC_BAR_Y, fill_w, 4U, CLK_AMBER);
    }

    for (i = 0U; i <= 4U; i++)
    {
        uint16_t tx = (uint16_t)(SEC_BAR_X + (SEC_BAR_W * i / 4U));
        LCD_DrawVLine(tx, 131U, 8U, CLK_LINE);
    }

    cache_bar_sec = seconds;
}

static void clk_render_date_row(uint16_t year, uint8_t month, uint8_t day,
                                uint8_t weekday)
{
    char date_text[16];

    snprintf(date_text, sizeof(date_text), "%04u-%02u-%02u",
             (unsigned)year, (unsigned)month, (unsigned)day);

    /* 日期 + 星期整行清除, 避免跨月/跨年字符串长度变化留残点 */
    LCD_DrawFillRect(10U, 90U, 171U, 19U, CLK_PANEL);
    LCD_WriteString(DATE_X, DATE_Y, date_text,
                    CLK_WHITE, CLK_PANEL, 2U);
    LCD_WriteString(WEEKDAY_X, DATE_Y, weekday_names[weekday],
                    CLK_AMBER, CLK_PANEL, 2U);
}

static void clk_render_calendar_info(uint16_t year, uint8_t month,
                                     uint8_t day, uint8_t weekday)
{
    char meta[24];
    char value[8];
    uint16_t doy = clk_day_of_year(year, month, day);
    uint8_t week = clk_iso_week(year, month, day, weekday);
    uint8_t weekend = (weekday == 0U || weekday == 6U) ? 1U : 0U;

    snprintf(meta, sizeof(meta), "DAY %03u / WK %02u",
             (unsigned)doy, (unsigned)week);
    LCD_DrawFillRect(10U, 116U, 194U, 10U, CLK_PANEL);
    LCD_WriteString(META_X, META_Y, meta, CLK_MUTED, CLK_PANEL, 1U);

    snprintf(value, sizeof(value), "%02u", (unsigned)week);
    clk_right_text(TODAY_INNER_R, 95U, 30U, value, CLK_WHITE);

    snprintf(value, sizeof(value), "%03u", (unsigned)doy);
    clk_right_text(TODAY_INNER_R, 110U, 30U, value, CLK_WHITE);

    clk_right_text(TODAY_INNER_R, 135U, 30U,
                   weekend ? "YES" : "NO",
                   weekend ? CLK_AMBER : CLK_WHITE);
}

static void clk_render_day_percent(uint8_t percent)
{
    char value[8];
    uint16_t fill_w;

    snprintf(value, sizeof(value), "%u%%", (unsigned)percent);
    clk_right_text(TODAY_INNER_R, 28U, 34U, value, CLK_WHITE);

    LCD_DrawFillRect((uint16_t)(DAY_BAR_X + 1U),
                     (uint16_t)(DAY_BAR_Y + 1U),
                     (uint16_t)(DAY_BAR_W - 2U),
                     (uint16_t)(DAY_BAR_H - 2U), CLK_INNER);

    fill_w = (uint16_t)(((DAY_BAR_W - 2U) * percent) / 100U);
    if (fill_w > 0U)
    {
        LCD_DrawFillRect((uint16_t)(DAY_BAR_X + 1U),
                         (uint16_t)(DAY_BAR_Y + 1U),
                         fill_w,
                         (uint16_t)(DAY_BAR_H - 2U), CLK_CYAN);
    }

    cache_day_pct = percent;
}

static void clk_render_metric(char *cache, size_t cache_size,
                              const char *value, uint16_t x,
                              uint16_t y, uint16_t clear_w,
                              uint16_t color)
{
    if (strcmp(cache, value) == 0)
    {
        return;
    }

    LCD_DrawFillRect(x, (uint16_t)(y - 1U), clear_w, 18U, CLK_PANEL);
    LCD_WriteString(x, y, value, color, CLK_PANEL, 2U);

    strncpy(cache, value, cache_size - 1U);
    cache[cache_size - 1U] = '\0';
}

/* ---------------- 天气像素图标 (16x16 逻辑网格, 2x 放大) ---------------- */

static void wx_block(uint16_t ox, uint16_t oy,
                     uint8_t gx, uint8_t gy, uint8_t gw, uint8_t gh,
                     uint16_t color)
{
    LCD_DrawFillRect((uint16_t)(ox + (uint16_t)gx * 2U),
                     (uint16_t)(oy + (uint16_t)gy * 2U),
                     (uint16_t)gw * 2U, (uint16_t)gh * 2U, color);
}

static void wx_icon_sun(uint16_t ox, uint16_t oy)
{
    wx_block(ox, oy, 7, 0, 2, 2, CLK_AMBER);
    wx_block(ox, oy, 7, 14, 2, 2, CLK_AMBER);
    wx_block(ox, oy, 0, 7, 2, 2, CLK_AMBER);
    wx_block(ox, oy, 14, 7, 2, 2, CLK_AMBER);
    wx_block(ox, oy, 3, 3, 2, 2, CLK_AMBER);
    wx_block(ox, oy, 11, 3, 2, 2, CLK_AMBER);
    wx_block(ox, oy, 3, 11, 2, 2, CLK_AMBER);
    wx_block(ox, oy, 11, 11, 2, 2, CLK_AMBER);
    wx_block(ox, oy, 5, 5, 6, 6, CLK_AMBER);
}

static void wx_icon_cloud(uint16_t ox, uint16_t oy, uint16_t color)
{
    wx_block(ox, oy, 5, 4, 6, 2, color);
    wx_block(ox, oy, 3, 6, 10, 2, color);
    wx_block(ox, oy, 2, 8, 12, 3, color);
    wx_block(ox, oy, 4, 11, 9, 2, color);
    wx_block(ox, oy, 4, 12, 9, 1, CLK_LINE);
}

static void wx_icon_rain(uint16_t ox, uint16_t oy)
{
    wx_icon_cloud(ox, oy, CLK_CLOUD);
    wx_block(ox, oy, 4, 14, 1, 2, CLK_BLUE);
    wx_block(ox, oy, 8, 14, 1, 2, CLK_BLUE);
    wx_block(ox, oy, 12, 14, 1, 2, CLK_BLUE);
}

static void wx_icon_snow(uint16_t ox, uint16_t oy)
{
    wx_icon_cloud(ox, oy, CLK_CLOUD);
    wx_block(ox, oy, 4, 14, 2, 2, CLK_WHITE);
    wx_block(ox, oy, 8, 14, 2, 2, CLK_WHITE);
    wx_block(ox, oy, 12, 14, 2, 2, CLK_WHITE);
}

static void wx_icon_storm(uint16_t ox, uint16_t oy)
{
    wx_icon_cloud(ox, oy, CLK_CLOUD);
    wx_block(ox, oy, 9, 13, 2, 1, CLK_AMBER);
    wx_block(ox, oy, 8, 14, 2, 1, CLK_AMBER);
    wx_block(ox, oy, 7, 15, 4, 1, CLK_AMBER);
    wx_block(ox, oy, 9, 16, 2, 1, CLK_AMBER);
    wx_block(ox, oy, 8, 17, 2, 1, CLK_AMBER);
    wx_block(ox, oy, 7, 18, 2, 1, CLK_AMBER);
}

static void clk_draw_weather_icon(uint8_t code, uint8_t valid)
{
    if (!valid)
    {
        wx_icon_cloud(WX_ICON_X, WX_ICON_Y, CLK_LINE);
        return;
    }

    if (code == 0U)
    {
        wx_icon_sun(WX_ICON_X, WX_ICON_Y);
    }
    else if (code == 1U || code == 2U)
    {
        wx_icon_sun(WX_ICON_X, WX_ICON_Y);
        wx_icon_cloud(WX_ICON_X, WX_ICON_Y, CLK_CLOUD);
    }
    else if (code == 3U || code == 45U || code == 48U)
    {
        wx_icon_cloud(WX_ICON_X, WX_ICON_Y, CLK_CLOUD);
    }
    else if ((code >= 71U && code <= 77U) ||
             code == 85U || code == 86U)
    {
        wx_icon_snow(WX_ICON_X, WX_ICON_Y);
    }
    else if (code >= 95U)
    {
        wx_icon_storm(WX_ICON_X, WX_ICON_Y);
    }
    else
    {
        /* 51~67, 80~82 及其余降水代码统一用雨云 */
        wx_icon_rain(WX_ICON_X, WX_ICON_Y);
    }
}

static const char *clk_weather_condition(uint8_t code, uint8_t valid)
{
    if (!valid)
    {
        return "WAIT DATA";
    }
    if (code == 0U)
    {
        return "SUNNY";
    }
    if (code == 1U || code == 2U)
    {
        return "PARTLY";
    }
    if (code == 3U || code == 45U || code == 48U)
    {
        return "CLOUDY";
    }
    if ((code >= 71U && code <= 77U) || code == 85U || code == 86U)
    {
        return "SNOW";
    }
    if (code >= 95U)
    {
        return "STORM";
    }
    if ((code >= 51U && code <= 67U) || (code >= 80U && code <= 82U))
    {
        return "RAIN";
    }
    return "CLOUDY";
}

static void clk_render_weather(const ESP_Weather_t *weather)
{
    char temp_text[12];
    char metric_text[24];
    char updated_text[12];
    uint8_t valid;
    int temp_abs;

    valid = (weather != NULL &&
             weather->version > 0U &&
             weather->temp_x10 != ESP_WX_TEMP_INVALID_X10 &&
             weather->humidity != ESP_WX_HUMIDITY_INVALID &&
             weather->code != ESP_WX_CODE_INVALID) ? 1U : 0U;

    /* 左侧室外区整体清除; 右边界到分隔线 x=171 前 */
    LCD_DrawFillRect(WX_CONTENT_X, WX_CONTENT_Y,
                     (uint16_t)(WX_DIVIDER_1_X - WX_CONTENT_X - 1U),
                     42U, CLK_PANEL);

    if (valid)
    {
        temp_abs = (weather->temp_x10 < 0)
                   ? -weather->temp_x10 : weather->temp_x10;
        snprintf(temp_text, sizeof(temp_text), "%s%d.%dC",
                 (weather->temp_x10 < 0) ? "-" : "",
                 temp_abs / 10, temp_abs % 10);
    }
    else
    {
        snprintf(temp_text, sizeof(temp_text), "--.-C");
    }

    LCD_WriteString(WX_TEMP_X, WX_TEMP_Y, temp_text,
                    valid ? CLK_WHITE : CLK_MUTED,
                    CLK_PANEL, 2U);

    LCD_WriteString(WX_TEMP_X, WX_LABEL_Y,
                    clk_weather_condition(valid ? weather->code :
                                                ESP_WX_CODE_INVALID,
                                          valid),
                    valid ? CLK_AMBER : CLK_MUTED,
                    CLK_PANEL, 1U);

    if (valid && weather->wind_x10 != ESP_WX_WIND_INVALID_X10)
    {
        snprintf(metric_text, sizeof(metric_text), "H%u%% W%u.%01u",
                 (unsigned)weather->humidity,
                 (unsigned)(weather->wind_x10 / 10U),
                 (unsigned)(weather->wind_x10 % 10U));
    }
    else if (valid)
    {
        snprintf(metric_text, sizeof(metric_text), "H%u%% W--",
                 (unsigned)weather->humidity);
    }
    else
    {
        snprintf(metric_text, sizeof(metric_text), "H-- W--");
    }

    LCD_WriteString(clk_right_x(WX_METRIC_R, metric_text), WX_LABEL_Y,
                    metric_text, CLK_MUTED, CLK_PANEL, 1U);

    clk_draw_weather_icon(valid ? weather->code : ESP_WX_CODE_INVALID, valid);

    if (valid && weather->obs_time[0] != '\0' &&
        weather->obs_time[2] == ':')
    {
        snprintf(updated_text, sizeof(updated_text), "UPD %s",
                 weather->obs_time);
    }
    else
    {
        snprintf(updated_text, sizeof(updated_text), "UPD --:--");
    }
    clk_right_text(TODAY_INNER_R, 160U,
                   62U, updated_text, CLK_MUTED);
}

static void clk_sample_environment(void)
{
    AHT20_Data_t env;
    char value[8];

    if (AHT20_Read(&env) != HAL_OK || env.valid == false)
    {
        return;
    }

    int text_len = fx_format_float(value, sizeof(value), env.temperature, 1U);
    if ((text_len > 0) && ((size_t)text_len + 2U <= sizeof(value)))
    {
        value[text_len] = 'C';
        value[text_len + 1] = '\0';
    }
    clk_render_metric(cache_temp, sizeof(cache_temp),
                      value, IN_TEMP_X, 182U, 62U, CLK_WHITE);

    /* 湿度用整数百分比: 100% 为 4 个字符, 在 60px 窄列中不会越界 */
    text_len = fx_format_float(value, sizeof(value), env.humidity, 0U);
    if ((text_len > 0) && ((size_t)text_len + 2U <= sizeof(value)))
    {
        value[text_len] = '%';
        value[text_len + 1] = '\0';
    }
    clk_render_metric(cache_humidity, sizeof(cache_humidity),
                      value, IN_HUM_X, 182U, 60U, CLK_CYAN);
}

/* ------------------------------------------------------------------ */
/*  翻页动画 (HH:MM 与秒位共用)                                          */
/* ------------------------------------------------------------------ */

static void clk_add_flip_task(uint16_t x, uint16_t y,
                              char old_ch, char new_ch,
                              uint8_t size, uint16_t color,
                              char *cache_char)
{
    if (flip_task_count >= MAX_FLIPS)
    {
        return;
    }

    flip_tasks[flip_task_count].x = x;
    flip_tasks[flip_task_count].y = y;
    flip_tasks[flip_task_count].old_ch = old_ch;
    flip_tasks[flip_task_count].new_ch = new_ch;
    flip_tasks[flip_task_count].size = size;
    flip_tasks[flip_task_count].color = color;
    flip_tasks[flip_task_count].cache_char = cache_char;
    flip_task_count++;
}

static void RTC_LCD_RenderFlipFrame(int step)
{
    uint8_t t;

    for (t = 0U; t < flip_task_count; t++)
    {
        uint16_t x = flip_tasks[t].x;
        uint16_t y = flip_tasks[t].y;
        uint16_t cw = (uint16_t)(6U * flip_tasks[t].size);
        uint16_t ch = (uint16_t)(8U * flip_tasks[t].size);
        int16_t offset = (int16_t)((step * ch) / FLIP_FRAMES);

        LCD_DrawFillRect(x, y, cw, ch, CLK_PANEL);

        LCD_WriteCharClip((int16_t)x, (int16_t)(y - offset),
                          flip_tasks[t].old_ch,
                          flip_tasks[t].color, CLK_PANEL,
                          flip_tasks[t].size,
                          (int16_t)x, (int16_t)y,
                          (int16_t)cw, (int16_t)ch);

        LCD_WriteCharClip((int16_t)x,
                          (int16_t)(y + ch - offset),
                          flip_tasks[t].new_ch,
                          flip_tasks[t].color, CLK_PANEL,
                          flip_tasks[t].size,
                          (int16_t)x, (int16_t)y,
                          (int16_t)cw, (int16_t)ch);
    }
}

static void RTC_LCD_FlipFinish(void)
{
    uint8_t t;

    for (t = 0U; t < flip_task_count; t++)
    {
        uint16_t cw = (uint16_t)(6U * flip_tasks[t].size);
        uint16_t ch = (uint16_t)(8U * flip_tasks[t].size);

        LCD_DrawFillRect(flip_tasks[t].x, flip_tasks[t].y,
                         cw, ch, CLK_PANEL);
        LCD_WriteChar(flip_tasks[t].x, flip_tasks[t].y,
                      flip_tasks[t].new_ch,
                      flip_tasks[t].color, CLK_PANEL,
                      flip_tasks[t].size);

        /* 动画定格后再提交缓存, 动画期间到达的新时间可在下一轮补翻 */
        if (flip_tasks[t].cache_char != NULL)
        {
            *flip_tasks[t].cache_char = flip_tasks[t].new_ch;
        }
    }
    flip_task_count = 0U;
}

/* ------------------------------------------------------------------ */
/*  初始化与周期更新                                                     */
/* ------------------------------------------------------------------ */

void RTC_LCD_PrepareRedraw(void)
{
    /* 页面扫描过渡开始前调用一次, 保证电量/充电状态为最新且不随条带重复采样 */
    ADC_Scan();
}

void RTC_LCD_Init(void)
{
    uint8_t hh, mm, ss, y, mo, d, wd;
    uint8_t bat_pct;
    uint8_t charging;
    uint8_t wifi_state;
    char hm[8];
    char sec_text[5];
    char date_text[16];

    cache_hm[0] = '\0';
    cache_ss[0] = '\0';
    cache_bar_sec = 0xFFU;
    cache_date[0] = '\0';
    cache_day_pct = 0xFFU;
    cache_temp[0] = '\0';
    cache_humidity[0] = '\0';
    cache_wx_version = 0xFFFFFFFFU;

    LCD_Clear(CLK_BG);
    clk_draw_header();
    clk_draw_footer();
    clk_draw_static_frame();

    rtc_get_datetime_bare(&y, &mo, &d, &wd, &hh, &mm, &ss);

    snprintf(hm, sizeof(hm), "%02u:%02u",
             (unsigned)hh, (unsigned)mm);
    snprintf(sec_text, sizeof(sec_text), "%02u", (unsigned)ss);
    clk_render_hm(hm);
    clk_render_second_digits(sec_text);
    clk_render_second_bar(ss);

    snprintf(date_text, sizeof(date_text), "%04u-%02u-%02u",
             (unsigned)(2000U + y), (unsigned)mo, (unsigned)d);
    clk_render_date_row((uint16_t)(2000U + y), mo, d, wd);
    clk_render_calendar_info((uint16_t)(2000U + y), mo, d, wd);
    strncpy(cache_date, date_text, sizeof(cache_date) - 1U);
    cache_date[sizeof(cache_date) - 1U] = '\0';

    clk_render_day_percent(clk_day_percent(hh, mm, ss));

    /* 室内温湿度首帧占位, 首次 Update 立即尝试 AHT20 采样 */
    clk_render_metric(cache_temp, sizeof(cache_temp),
                      "--.-C", IN_TEMP_X, 182U, 62U, CLK_MUTED);
    clk_render_metric(cache_humidity, sizeof(cache_humidity),
                      "--%", IN_HUM_X, 182U, 60U, CLK_MUTED);

    /* 室外天气读取 ESP8266 驱动缓存; 尚未联网查询时显示 NO DATA */
    {
        ESP_Weather_t weather;
        uint8_t has_weather = ESP_GetWeather(&weather);
        clk_render_weather(&weather);
        cache_wx_version = has_weather ? ESP_WeatherVersion() : 0U;
    }

    /* 首次进入时钟页时采一次; 扫描过渡的后续条带由 RTC_LCD_PrepareRedraw()
       在过渡开始前统一采样, first_run=0 时不在每次 Init 中重复扫描。 */
    if (first_run)
    {
        ADC_Scan();
    }

    bat_pct = RTC_Battery_Percent();
    charging = Battery_IsCharging() ? 1U : 0U;

    wifi_state = ESP_GetWifiState();
    RTC_LCD_DrawBattery(bat_pct);
    RTC_LCD_DrawWifi(wifi_state);

    drawn_bat_pct = bat_pct;
    drawn_charging = charging;
    drawn_wifi_state = wifi_state;

    last_bat_tick = HAL_GetTick();
    /* 让首次 Update 时环境采样周期立即到期 (无符号差值在 tick 较小时仍成立) */
    last_env_tick = HAL_GetTick() - ENV_REFRESH_PERIOD_MS;

    flip_active = 0U;
    flip_cur_step = 0U;
    flip_task_count = 0U;
    first_run = 0U;
}

void RTC_LCD_Update(void)
{
    uint8_t hh, mm, ss, y, mo, d, wd;
    uint32_t now;
    char hm[8];
    char sec_text[5];
    char date_text[16];
    uint8_t day_pct;
    uint8_t wifi_state;

    if (first_run)
    {
        RTC_LCD_Init();
        return;
    }

    rtc_get_datetime_bare(&y, &mo, &d, &wd, &hh, &mm, &ss);
    now = HAL_GetTick();

    snprintf(hm, sizeof(hm), "%02u:%02u",
             (unsigned)hh, (unsigned)mm);
    snprintf(sec_text, sizeof(sec_text), "%02u", (unsigned)ss);
    snprintf(date_text, sizeof(date_text), "%04u-%02u-%02u",
             (unsigned)(2000U + y), (unsigned)mo, (unsigned)d);

    /* ---- 推进非阻塞翻页动画 ---- */
    if (flip_active)
    {
        while ((now - flip_last_tick) >= FLIP_DELAY_MS)
        {
            flip_cur_step++;
            flip_last_tick += FLIP_DELAY_MS;

            if (flip_cur_step > FLIP_FRAMES)
            {
                RTC_LCD_FlipFinish();
                flip_active = 0U;
                break;
            }
            RTC_LCD_RenderFlipFrame((int)flip_cur_step);
        }

        /* 动画可能已推进数十毫秒; 后续新建任务使用最新 tick, 避免快进 */
        now = HAL_GetTick();
    }

    /* ---- 跨日: 日期、周数、年内日、周末状态一起刷新 ---- */
    if (strcmp(date_text, cache_date) != 0)
    {
        uint16_t year = (uint16_t)(2000U + y);

        clk_render_date_row(year, mo, d, wd);
        clk_render_calendar_info(year, mo, d, wd);

        strncpy(cache_date, date_text, sizeof(cache_date) - 1U);
        cache_date[sizeof(cache_date) - 1U] = '\0';
    }

    /* ---- 当天进度, 百分比变化时才重绘 ---- */
    day_pct = clk_day_percent(hh, mm, ss);
    if (day_pct != cache_day_pct)
    {
        clk_render_day_percent(day_pct);
    }

    /* ---- 秒进度条即时跟随; 秒数字加入下面的翻页任务 ---- */
    if (ss != cache_bar_sec)
    {
        clk_render_second_bar(ss);
    }

    /* ---- HH:MM + SS 翻页检测 ----
       动画进行中不重复建任务; 缓存字符在翻页定格时由任务回写。 */
    if (!flip_active &&
        (strcmp(hm, cache_hm) != 0 || strcmp(sec_text, cache_ss) != 0))
    {
        uint8_t i;

        flip_task_count = 0U;

        for (i = 0U; i < HM_CHAR_COUNT; i++)
        {
            if (hm[i] == ':' || hm[i] == cache_hm[i])
            {
                continue;
            }

            clk_add_flip_task((uint16_t)(TIME_X + i * HM_CHAR_W),
                              TIME_Y, cache_hm[i], hm[i],
                              HM_SIZE, CLK_WHITE, &cache_hm[i]);
        }

        for (i = 0U; i < SEC_CHAR_COUNT; i++)
        {
            if (sec_text[i] == cache_ss[i])
            {
                continue;
            }

            clk_add_flip_task(
                (uint16_t)(SEC_VALUE_X + i * SEC_CHAR_W),
                SEC_VALUE_Y, cache_ss[i], sec_text[i],
                SEC_SIZE, CLK_AMBER, &cache_ss[i]);
        }

        if (flip_task_count > 0U)
        {
            flip_active = 1U;
            flip_cur_step = 1U;
            flip_last_tick = now;
            RTC_LCD_RenderFlipFrame(1);
        }
        else
        {
            /* 理论上不会进入 (差异只可能来自数字位); 兜底同步避免死循环 */
            strncpy(cache_hm, hm, sizeof(cache_hm) - 1U);
            cache_hm[sizeof(cache_hm) - 1U] = '\0';
            strncpy(cache_ss, sec_text, sizeof(cache_ss) - 1U);
            cache_ss[sizeof(cache_ss) - 1U] = '\0';
        }
    }

    /* ---- 顶栏 WiFi ---- */
    wifi_state = ESP_GetWifiState();
    if (wifi_state != drawn_wifi_state)
    {
        RTC_LCD_DrawWifi(wifi_state);
        drawn_wifi_state = wifi_state;
    }

    /* ---- 室外天气: ESP_NetTask 已在主循环前完成低频 HTTP 更新 ---- */
    {
        uint32_t weather_version = ESP_WeatherVersion();

        if (weather_version != cache_wx_version)
        {
            ESP_Weather_t weather;

            ESP_GetWeather(&weather);
            clk_render_weather(&weather);
            cache_wx_version = weather_version;
        }
    }

    /* ---- 电池: 2s 采样, 只刷新顶栏组件 ---- */
    if ((now - last_bat_tick) >= BATTERY_REFRESH_PERIOD_MS)
    {
        uint8_t bat_pct;
        uint8_t charging;

        last_bat_tick = now;
        ADC_Scan();
        bat_pct = RTC_Battery_Percent();
        charging = Battery_IsCharging() ? 1U : 0U;

        if ((charging != drawn_charging) ||
            (!charging && bat_pct != drawn_bat_pct))
        {
            RTC_LCD_DrawBattery(bat_pct);
        }

        drawn_bat_pct = bat_pct;
        drawn_charging = charging;
    }

    /* ---- 室内温湿度: 5s 采样一次; 失败时保留上一次有效值 ---- */
    if ((now - last_env_tick) >= ENV_REFRESH_PERIOD_MS)
    {
        last_env_tick = now;
        clk_sample_environment();
    }
}
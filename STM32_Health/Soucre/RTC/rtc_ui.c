/**
 * @file    rtc_ui.c
 * @brief   RTC 上层 UI 实现: 串口时间打印 / 时间设置 / LCD 翻页时钟
 *
 * LCD 翻页效果原理:
 *   - 每秒生成时间字符串 "HH:MM:SS", 与上一帧逐位比较;
 *   - 对发生变化的数字位 (排除冒号) 创建翻页任务, 分 FLIP_FRAMES 帧绘制
 *     "旧字符上移 + 新字符从下方移入" 的动画, 模拟机械翻页钟;
 *   - 右上角常驻电池图标与百分比, 由 ADC 采集 VBAT 换算.
 *
 * 非阻塞设计:
 *   - 翻页动画不再用 HAL_Delay 阻塞, 改为按 HAL_GetTick() 推进帧;
 *   - RTC_LCD_Update() 每次被调用只推进"已到期"的帧, 主循环可继续跑其他任务
 *     (如 MAX30102 采样), 不会被 ~98ms 的翻页卡住;
 *   - 电量 / 日期变化慢, 分别做分频与变化检测, 减少无谓的 SPI 刷屏.
 */
#include "rtc_ui.h"
#include "rtc_bare.h"
#include "st7789v.h"
#include "alarm.h"
#include "dashboard.h"
#include "esp8266.h"
#include "stm32f1xx_hal.h"
#include <stdio.h>
#include <string.h>

/* 星期缩写 (索引 0=周日) */
static const char *weekday_names[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};

/* ---- 翻页动画参数 ---- */
#define FLIP_FRAMES   7     /* 翻页分帧数 (越多越平滑, 耗时越长) */
#define FLIP_DELAY    14    /* 每帧之间的延时 (ms) */

/* ---- 字符尺寸 (st7789v 基础字模 6x8, 乘以缩放系数) ---- */
#define TIME_SIZE     6     /* 时间数字缩放 */
#define DATE_SIZE     2     /* 日期文字缩放 */
#define TIME_CHAR_W   (6 * TIME_SIZE)
#define TIME_CHAR_H   (8 * TIME_SIZE)
#define DATE_CHAR_W   (6 * DATE_SIZE)
#define DATE_CHAR_H   (8 * DATE_SIZE)

#define MAX_FLIPS     8     /* 单帧最多同时翻页的位数 (时间串共 8 字符) */

/* ---- 电池电压换算 (线性映射, 未做精细校准) ---- */
#define BATTERY_FULL_V        4.2f
#define BATTERY_EMPTY_V       3.2f
#define BATTERY_REFRESH_PERIOD_MS   2000U    /* 与仪表盘一致: 2s 采样一次, 充电状态切换更及时 */
#define RTC_STATUS_Y          8U

/** 单个数字位的翻页任务描述 */
typedef struct {
    uint16_t x;        /* 该位在 LCD 上的 x 坐标 */
    uint16_t y;        /* 该位在 LCD 上的 y 坐标 */
    char old_ch;       /* 旧字符 (翻出) */
    char new_ch;       /* 新字符 (翻入) */
} FlipTask;

static FlipTask flip_tasks[MAX_FLIPS];   /* 本帧待翻页的位 */
static uint8_t   flip_task_count;        /* 本帧翻页位数 */

/* 非阻塞翻页状态机 */
static uint8_t   flip_active = 0;        /* 翻页动画是否进行中 */
static uint8_t   flip_cur_step = 0;      /* 当前帧号 (1~FLIP_FRAMES); 0 = 空闲 */
static uint32_t  flip_last_tick = 0;     /* 上一帧渲染的 tick */

/* 时间 / 日期字符串在屏幕上的绘制起点 (居中计算) */
static uint16_t time_x_start, time_y_start;
static uint16_t date_x_start, date_y_start;
static uint16_t fg_color, bg_color;

static char last_time_str[9];            /* 上一帧时间串, 用于比较变化位 */
static char last_date_str[20];           /* 上一次绘制的日期串, 未变则不重绘 */
static uint32_t last_bat_tick = 0;       /* 上一次刷新电量的 tick */
static uint8_t  drawn_bat_pct = 0xFFU;    /* 已绘制的电量百分比, 用于变化检测 */
static uint8_t  drawn_charging = 0xFFU;  /* 已绘制的充电状态 */
static uint8_t  drawn_wifi_state = 0xFFU;/* 已绘制的 WiFi 状态 */
static uint8_t first_run = 1;            /* 首次进入 Update 时需先 Init */

/* ------------------------------------------------------------------ */
/*  串口 / 设置接口                                                     */
/* ------------------------------------------------------------------ */

void RTC_PrintTime(void)
{
    uint8_t h, m, s, y, mo, d, w;
    /* 原子读取: 日期与时间来自同一次计数器读数, 杜绝跨午夜不一致 */
    rtc_get_datetime_bare(&y, &mo, &d, &w, &h, &m, &s);

    /* 先刷新 ADC 缓存, 否则 Battery_GetVoltage 返回的是别处上一次扫描的旧值 (上电初值为 0) */
    ADC_Scan();
    float vbat = Battery_GetVoltage();

    printf("[RTC] %04d-%02d-%02d %s %02d:%02d:%02d  BAT: %.2fV\r\n",
           2000 + y, mo, d, weekday_names[w], h, m, s, vbat);
}

void RTC_SetTime(uint8_t year, uint8_t month, uint8_t day,
                 uint8_t hours, uint8_t minutes, uint8_t seconds)
{
    /* 原子写入: 一次计算 + 一次写计数器, 避免 set_time/set_date 分两次写之间自增 1 秒 */
    rtc_set_datetime_bare(year, month, day, hours, minutes, seconds);

    /* 标记 RTC 已配置: 上电时检测此魔数可跳过重新初始化, 保留 VBAT 保持的时间 */
    HAL_PWR_EnableBkUpAccess();
    BKP->DR1 = RTC_CONFIGURED_MAGIC;
}

/* ------------------------------------------------------------------ */
/*  电池                                                                */
/* ------------------------------------------------------------------ */

/** 读取电池电压并换算为百分比 (0~100), 越界截断 */
static uint8_t RTC_Battery_Percent(void)
{
    ADC_Scan();
    float vbat = Battery_GetVoltage();
    float pct = (vbat - BATTERY_EMPTY_V) / (BATTERY_FULL_V - BATTERY_EMPTY_V) * 100.0f;
    if (pct > 100.0f) pct = 100.0f;
    if (pct < 0.0f)   pct = 0.0f;
    return (uint8_t)pct;
}

/** 右上角状态区中电池图标的 x 坐标 (WiFi 文本排在它左边) */
static uint16_t RTC_StatusBatX(void)
{
    return (uint16_t)(LCD_GetWidth() - 46U);
}

/** 在屏幕右上角绘制电池状态; 充电时由公共绘制层改为闪电并隐藏百分比 */
static void RTC_LCD_DrawBattery(uint8_t percent)
{
    Dashboard_DrawBatteryAt(RTC_StatusBatX(), RTC_STATUS_Y, percent,
                            Battery_IsCharging(), fg_color, bg_color);
}

/** 在电池左侧绘制 WiFi 连接状态文本 */
static void RTC_LCD_DrawWifi(uint8_t state)
{
    Dashboard_DrawWifiAt(RTC_StatusBatX(), RTC_STATUS_Y, state, bg_color);
}

/* ------------------------------------------------------------------ */
/*  LCD 翻页时钟                                                        */
/* ------------------------------------------------------------------ */

void RTC_LCD_Init(void)
{
    fg_color = ST7789V_WHITE;
    bg_color = ST7789V_BLACK;

    uint16_t w = LCD_GetWidth();
    uint16_t h = LCD_GetHeight();

    /* 时间串 8 字符居中 */
    uint16_t time_str_w = 8 * TIME_CHAR_W;
    time_x_start = (w - time_str_w) / 2;
    time_y_start = h / 2 - TIME_CHAR_H / 2 + 20;

    /* 日期串 14 字符居中, 位于时间上方 */
    uint16_t date_str_w = 14 * DATE_CHAR_W;
    date_x_start = (w - date_str_w) / 2;
    date_y_start = time_y_start - DATE_CHAR_H - 24;

    LCD_Clear(bg_color);

    uint8_t hh, mm, ss, y, mo, d, wd;
    rtc_get_datetime_bare(&y, &mo, &d, &wd, &hh, &mm, &ss);

    char t_str[12];
    snprintf(t_str, sizeof(t_str), "%02d:%02d:%02d", hh, mm, ss);
    for (int i = 0; i < 8; i++)
    {
        LCD_WriteChar(time_x_start + i * TIME_CHAR_W, time_y_start,
                      t_str[i], fg_color, bg_color, TIME_SIZE);
    }
    strcpy(last_time_str, t_str);

    /* 首帧绘制日期串并记录, 后续仅在变化时重绘 */
    char date_str[20];
    snprintf(date_str, sizeof(date_str), "%04d-%02d-%02d %s",
             2000 + y, mo, d, weekday_names[wd]);
    LCD_WriteString(date_x_start, date_y_start, date_str, fg_color, bg_color, DATE_SIZE);
    strcpy(last_date_str, date_str);

    last_bat_tick = HAL_GetTick();

    uint8_t bat_pct = RTC_Battery_Percent();   /* 内部 ADC_Scan 会更新充电判定 */
    uint8_t charging = Battery_IsCharging() ? 1U : 0U;
    uint8_t wifi_state = ESP_GetWifiState();

    RTC_LCD_DrawBattery(bat_pct);
    RTC_LCD_DrawWifi(wifi_state);

    drawn_bat_pct = bat_pct;
    drawn_charging = charging;
    drawn_wifi_state = wifi_state;

    flip_active = 0;
    flip_cur_step = 0;
    first_run = 0;
}

/**
 * @brief 绘制翻页动画的第 step 帧: 旧字符向上偏移、新字符从下方移入, 裁剪到单元格内
 * @param step 1 ~ FLIP_FRAMES
 */
static void RTC_LCD_RenderFlipFrame(int step)
{
    for (int t = 0; t < flip_task_count; t++)
    {
        uint16_t x = flip_tasks[t].x;
        uint16_t y = flip_tasks[t].y;
        uint16_t cw = TIME_CHAR_W;
        uint16_t ch_ = TIME_CHAR_H;
        int16_t offset = (int16_t)((step * ch_) / FLIP_FRAMES);

        LCD_DrawFillRect(x, y, cw, ch_, bg_color);   /* 清单元格, 消除残影 */

        /* 旧字符: 从原位向上移 offset (移出视口) */
        LCD_WriteCharClip((int16_t)x, (int16_t)(y - offset), flip_tasks[t].old_ch,
                          fg_color, bg_color, TIME_SIZE,
                          (int16_t)x, (int16_t)y, (int16_t)cw, (int16_t)ch_);

        /* 新字符: 从下方 ch_-offset 处移入 */
        LCD_WriteCharClip((int16_t)x, (int16_t)(y + ch_ - offset), flip_tasks[t].new_ch,
                          fg_color, bg_color, TIME_SIZE,
                          (int16_t)x, (int16_t)y, (int16_t)cw, (int16_t)ch_);
    }
}

/** 翻页动画结束: 把所有变化位的新字符定格在单元格内, 确保末尾干净无残影 */
static void RTC_LCD_FlipFinish(void)
{
    for (int t = 0; t < flip_task_count; t++)
    {
        LCD_DrawFillRect(flip_tasks[t].x, flip_tasks[t].y,
                         TIME_CHAR_W, TIME_CHAR_H, bg_color);
        LCD_WriteChar(flip_tasks[t].x, flip_tasks[t].y,
                      flip_tasks[t].new_ch, fg_color, bg_color, TIME_SIZE);
    }
    flip_task_count = 0;
}

void RTC_LCD_Update(void)
{
    uint8_t hh, mm, ss, y, mo, d, w;
    /* 原子读取, 保证日期与时间一致 */
    rtc_get_datetime_bare(&y, &mo, &d, &w, &hh, &mm, &ss);

    char t_str[12];
    snprintf(t_str, sizeof(t_str), "%02d:%02d:%02d", hh, mm, ss);

    char date_str[20];
    snprintf(date_str, sizeof(date_str), "%04d-%02d-%02d %s",
             2000 + y, mo, d, weekday_names[w]);

    uint32_t now = HAL_GetTick();

    /* 首次调用先完成初始化绘制, 不做翻页比较 */
    if (first_run)
    {
        RTC_LCD_Init();
        return;
    }

    /* ---- 推进正在进行的翻页动画 (非阻塞) ----
       一次调用可能推进多帧 (取决于距上次调用经过了几个 FLIP_DELAY),
       用 flip_last_tick += FLIP_DELAY 而非 = now, 保持帧节奏不漂移;
       动画总时长恒为 FLIP_FRAMES*FLIP_DELAY (≈98ms), 但不阻塞主循环. */
    if (flip_active)
    {
        while ((now - flip_last_tick) >= FLIP_DELAY)
        {
            flip_cur_step++;
            flip_last_tick += FLIP_DELAY;
            if (flip_cur_step > FLIP_FRAMES)
            {
                RTC_LCD_FlipFinish();
                flip_active = 0;
                break;
            }
            RTC_LCD_RenderFlipFrame(flip_cur_step);
        }
        /* 翻页进行中不检测新变化 (last_time_str 已在启动时更新) */
    }

    /* ---- 日期串: 仅在变化时重绘 (跨午夜才变, 平时省 SPI 带宽) ---- */
    if (strcmp(date_str, last_date_str) != 0)
    {
        LCD_WriteString(date_x_start, date_y_start, date_str, fg_color, bg_color, DATE_SIZE);
        strcpy(last_date_str, date_str);
    }

    /* ---- 检测时间变化, 启动新一轮翻页 ---- */
    if (!flip_active)
    {
        flip_task_count = 0;
        for (int i = 0; i < 8 && flip_task_count < MAX_FLIPS; i++)
        {
            if (t_str[i] != ':' && t_str[i] != last_time_str[i])
            {
                flip_tasks[flip_task_count].x = time_x_start + i * TIME_CHAR_W;
                flip_tasks[flip_task_count].y = time_y_start;
                flip_tasks[flip_task_count].old_ch = last_time_str[i];
                flip_tasks[flip_task_count].new_ch = t_str[i];
                flip_task_count++;
            }
        }
        if (flip_task_count > 0)
        {
            flip_active = 1;
            flip_cur_step = 1;
            flip_last_tick = now;
            RTC_LCD_RenderFlipFrame(1);
        }
        /* 立即更新基准串: 翻页期间的后续调用不会重复检测到这些变化 */
        strcpy(last_time_str, t_str);
    }

    /* ---- WiFi 状态: getter 很轻量, 每次 Update 检查变化即可, 状态不变不刷屏 ---- */
    uint8_t wifi_state = ESP_GetWifiState();
    if (wifi_state != drawn_wifi_state)
    {
        RTC_LCD_DrawWifi(wifi_state);
        drawn_wifi_state = wifi_state;
    }

    /* ---- 电池: 2s 采样一次; 只有充电状态切换或非充电时百分比变化才重绘 ---- */
    if ((now - last_bat_tick) >= BATTERY_REFRESH_PERIOD_MS)
    {
        last_bat_tick = now;

        uint8_t bat_pct = RTC_Battery_Percent();   /* ADC_Scan 会更新充电判定 */
        uint8_t charging = Battery_IsCharging() ? 1U : 0U;

        if ((charging != drawn_charging) ||
            (!charging && bat_pct != drawn_bat_pct))
        {
            RTC_LCD_DrawBattery(bat_pct);
        }

        drawn_bat_pct = bat_pct;
        drawn_charging = charging;
    }
}
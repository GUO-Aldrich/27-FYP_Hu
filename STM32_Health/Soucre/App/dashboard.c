/**
 * @file    dashboard.c
 * @brief   健康监测仪表盘绘制实现
 *
 * 实现要点:
 *   - 布局尺寸在 Dashboard_Init 里按当前屏幕分辨率算一次, 其余函数只引用坐标;
 *   - 文本: 定宽字段 + 内容缓存, 只有内容变化才 "清字段 -> 写新串", 省 SPI 带宽;
 *   - 曲线: 逐列 1px 竖条 (LCD_DrawFillRect) 绘制, 相比逐像素 Bresenham 把
 *     每次刷新的 SPI 事务数从 ~1000 降到 ~300, 主循环占用从几十 ms 降到 ~10ms.
 */
#include "dashboard.h"
#include "fixed_util.h"
#include <stdio.h>
#include <string.h>

/** 屏幕矩形 */
typedef struct {
    uint16_t x, y, w, h;
} Rect_t;

/* ---------------- 320x240 HUD 布局常量 ---------------- */
#define DASH_MARGIN          5U
#define DASH_CARD_GAP        5U
#define DASH_HEADER_H        18U
#define DASH_FOOTER_Y        220U

#define DASH_VITAL_Y         22U
#define DASH_VITAL_H         58U

#define DASH_WAVE_Y          84U
#define DASH_WAVE_H          86U
#define DASH_PLOT_DX         6U
#define DASH_PLOT_Y_DY       16U
#define DASH_PLOT_BOTTOM     8U

#define DASH_BOTTOM_Y        174U
#define DASH_BOTTOM_H        40U
#define DASH_ENV_W           126U
#define DASH_BOTTOM_GAP      6U

#define DASH_BAT_X           246U
#define DASH_BAT_Y           5U
#define DASH_WIFI_X          181U
#define DASH_WIFI_W          57U
#define STATUS_BAT_FIELD_W   46U

#define DASH_KEY_TEXT_Y      225U

/* 波形纵轴量程: 每次扫描由上层按峰值自适应 (见 DashMgr_FeedPpg),
   这里只保留一个默认值, 供静态框架/首次绘制使用 */

static uint16_t sw;                           /* 当前屏幕宽度 (固定 320x240 横屏) */
static Rect_t r_hr, r_spo2, r_body;           /* 第一行三卡 */
static Rect_t r_wave, r_env, r_alarm;         /* 波形卡 / 环境卡 / 报警状态卡 */
static uint16_t plot_x, plot_y, plot_w, plot_h;  /* 波形绘图区 */
static uint16_t bat_x, bat_y;                    /* 电池图标原点 */

/* 文本缓存: 内容不变则不重绘, 同时充当"当前已显示值" */
static char cache_hr[16], cache_spo2[16], cache_body[16];
static char cache_env_t[16], cache_env_h[16];
static uint8_t cache_wave_live = 0xFFU;
static uint8_t cache_wifi_state = 0xFFU;
static uint8_t cache_bat_pct    = 0xFFU;
static uint8_t cache_bat_charge = 0xFFU;
static uint8_t cache_alarm_red     = 0xFFU;   /* 上次已绘制的红灯状态 */
static uint8_t cache_alarm_yellow   = 0xFFU;   /* 上次已绘制的黄灯状态 */
static uint8_t cache_alarm_beep     = 0xFFU;   /* 上次已绘制的蜂鸣器状态 */

/* ------------------------------------------------------------------ */
/*  内部工具                                                            */
/* ------------------------------------------------------------------ */

/** 画 HUD 卡片底 + 细边框 + 左上/右下角标 (与 CLK/ESP/SYS 页同源) */
static void dash_hud_panel(const Rect_t *r, uint16_t accent)
{
    LCD_DrawFillRect(r->x, r->y, r->w, r->h, DASH_COL_CARD);
    LCD_DrawRect(r->x, r->y, r->w, r->h, DASH_COL_BORDER);

    LCD_DrawHLine(r->x, r->y, 8U, accent);
    LCD_DrawVLine(r->x, r->y, 8U, accent);
    LCD_DrawHLine((uint16_t)(r->x + r->w - 8U),
                  (uint16_t)(r->y + r->h - 1U), 8U, accent);
    LCD_DrawVLine((uint16_t)(r->x + r->w - 1U),
                  (uint16_t)(r->y + r->h - 8U), 8U, accent);
}

static uint16_t dash_text_width(const char *s, uint8_t size)
{
    return (uint16_t)(strlen(s) * 6U * size);
}

static void dash_write_right(uint16_t right_x, uint16_t y, const char *s,
                             uint16_t fg, uint16_t bg, uint8_t size)
{
    uint16_t x = (uint16_t)(right_x - dash_text_width(s, size));
    LCD_WriteString(x, y, s, fg, bg, size);
}

/**
 * @brief 在定宽字段里写文本
 * @param field_w  字段宽度 (像素), 重绘前整块清背景, 保证不留残影
 * @param cache    该字段的内容缓存 (>= 16 字节), 内容相同直接返回
 */
static void draw_field(uint16_t x, uint16_t y, uint16_t field_w, uint8_t size,
                       const char *str, char *cache, uint16_t fg, uint16_t bg)
{
    if (strncmp(str, cache, 15) == 0) return;

    strncpy(cache, str, 15);
    cache[15] = '\0';

    LCD_DrawFillRect(x, y, field_w, (uint16_t)(8U * size), bg);
    LCD_WriteString(x, y, str, fg, bg, size);
}

/** 画绘图区背景 + 3 条水平参考网格 */
static void draw_plot_area(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    LCD_DrawFillRect(x, y, w, h, DASH_COL_PLOT_BG);
    for (uint8_t i = 1; i < 4; i++)
        LCD_DrawHLine(x, (uint16_t)(y + (uint32_t)h * i / 4U), w, DASH_COL_GRID);
}

/**
 * @brief 画一段连续折线 (逐列竖条), 用于波形与体温趋势
 * @note  空列自动用线性插值补齐, 因此样本数少于像素列数时也不会断线
 */
static void plot_segment(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1, uint16_t color)
{
    if (x1 <= x0) x1 = (uint16_t)(x0 + 1U);

    uint16_t prev = y0;
    for (uint16_t x = x0; x <= x1; x++)
    {
        uint16_t y = (uint16_t)(y0 + (int32_t)(y1 - y0) * (int32_t)(x - x0) / (int32_t)(x1 - x0));
        uint16_t top = (prev < y) ? prev : y;
        uint16_t bot = (prev < y) ? y : prev;
        LCD_DrawFillRect(x, top, 1, (uint16_t)(bot - top + 1U), color);
        prev = y;
    }
}

/* ------------------------------------------------------------------ */
/*  静态框架                                                            */
/* ------------------------------------------------------------------ */

static void dash_draw_logo(void)
{
    /* 8x7 像素心形, 与其他页面的方块/信号柱/仪表图标区分 */
    static const char heart[7][9] = {
        ".##.##..",
        "#######.",
        "########",
        "########",
        ".######.",
        "..####..",
        "...##..."
    };
    uint8_t row, col;

    for (row = 0U; row < 7U; row++)
    {
        for (col = 0U; col < 8U; col++)
        {
            if (heart[row][col] == '#')
            {
                LCD_DrawPixel((uint16_t)(7U + col), (uint16_t)(5U + row),
                              DASH_COL_HR);
            }
        }
    }
}

static void dash_draw_key_hint(uint16_t x, char key, const char *name,
                                uint8_t active)
{
    uint16_t border = active ? DASH_COL_HR : DASH_COL_BORDER;
    uint16_t key_col = active ? DASH_COL_HR : DASH_COL_LABEL;

    LCD_DrawFillRect(x, 224U, 11U, 10U, DASH_COL_CARD);
    LCD_DrawRect(x, 224U, 11U, 10U, border);
    LCD_WriteChar((uint16_t)(x + 2U), DASH_KEY_TEXT_Y, key,
                  key_col, DASH_COL_CARD, 1U);
    LCD_WriteString((uint16_t)(x + 13U), DASH_KEY_TEXT_Y, name,
                    DASH_COL_LABEL, DASH_COL_BG, 1U);
}

static void dash_draw_header(void)
{
    LCD_DrawFillRect(0U, 0U, sw, DASH_HEADER_H, DASH_COL_CARD);
    LCD_DrawHLine(0U, DASH_HEADER_H, sw, DASH_COL_BORDER);
    LCD_DrawHLine(0U, DASH_HEADER_H, 72U, DASH_COL_HR);

    dash_draw_logo();
    LCD_WriteString(22U, 5U, "HEALTH/DASH",
                    DASH_COL_WHITE, DASH_COL_CARD, 1U);
    LCD_WriteString(297U, 5U, "2/4",
                    DASH_COL_LABEL, DASH_COL_CARD, 1U);
}

static void dash_draw_footer(void)
{
    LCD_DrawHLine(0U, DASH_FOOTER_Y, sw, DASH_COL_BORDER);
    LCD_DrawHLine(0U, (uint16_t)(DASH_FOOTER_Y - 1U), 74U, DASH_COL_HR);
    LCD_DrawHLine(0U, DASH_FOOTER_Y, 74U, DASH_COL_HR);

    dash_draw_key_hint(50U, 'B', "NEXT", 1U);
    dash_draw_key_hint(5U,  'C', "PREV", 0U);

    LCD_DrawFillRect(262U, 228U, 11U, 3U, DASH_COL_BORDER);
    LCD_DrawFillRect(276U, 228U, 11U, 3U, DASH_COL_HR);
    LCD_DrawFillRect(290U, 228U, 11U, 3U, DASH_COL_BORDER);
    LCD_DrawFillRect(304U, 228U, 11U, 3U, DASH_COL_BORDER);
}

void Dashboard_Init(void)
{
    uint16_t panel_w;
    uint16_t vital_w;

    sw = LCD_GetWidth();

    panel_w = (uint16_t)(sw - 2U * DASH_MARGIN);
    vital_w = (uint16_t)((panel_w - 2U * DASH_CARD_GAP) / 3U);

    r_hr.x   = DASH_MARGIN;
    r_hr.y   = DASH_VITAL_Y;
    r_hr.w   = vital_w;
    r_hr.h   = DASH_VITAL_H;

    r_spo2.x = (uint16_t)(DASH_MARGIN + vital_w + DASH_CARD_GAP);
    r_spo2.y = DASH_VITAL_Y;
    r_spo2.w = vital_w;
    r_spo2.h = DASH_VITAL_H;

    r_body.x = (uint16_t)(DASH_MARGIN + 2U * (vital_w + DASH_CARD_GAP));
    r_body.y = DASH_VITAL_Y;
    r_body.w = vital_w;
    r_body.h = DASH_VITAL_H;

    r_wave.x = DASH_MARGIN;
    r_wave.y = DASH_WAVE_Y;
    r_wave.w = panel_w;
    r_wave.h = DASH_WAVE_H;

    r_env.x = DASH_MARGIN;
    r_env.y = DASH_BOTTOM_Y;
    r_env.w = DASH_ENV_W;
    r_env.h = DASH_BOTTOM_H;

    r_alarm.x = (uint16_t)(DASH_MARGIN + DASH_ENV_W + DASH_BOTTOM_GAP);
    r_alarm.y = DASH_BOTTOM_Y;
    r_alarm.w = (uint16_t)(panel_w - DASH_ENV_W - DASH_BOTTOM_GAP);
    r_alarm.h = DASH_BOTTOM_H;

    plot_x = (uint16_t)(r_wave.x + DASH_PLOT_DX);
    plot_y = (uint16_t)(r_wave.y + DASH_PLOT_Y_DY);
    plot_w = (uint16_t)(r_wave.w - 2U * DASH_PLOT_DX);
    plot_h = (uint16_t)(r_wave.h - DASH_PLOT_Y_DY - DASH_PLOT_BOTTOM);

    bat_x = DASH_BAT_X;
    bat_y = DASH_BAT_Y;

    /* 清空文本缓存, 强制后续首帧绘制 */
    cache_hr[0] = cache_spo2[0] = cache_body[0] = '\0';
    cache_env_t[0] = cache_env_h[0] = '\0';
    cache_wave_live = 0xFFU;
    cache_wifi_state = 0xFFU;
    cache_bat_pct    = 0xFFU;
    cache_bat_charge = 0xFFU;
    cache_alarm_red     = 0xFFU;
    cache_alarm_yellow   = 0xFFU;
    cache_alarm_beep     = 0xFFU;

    LCD_Clear(DASH_COL_BG);
    dash_draw_header();
    dash_draw_footer();

    /* WiFi / 电池状态区由 DashMgr_Redraw 调用对应绘制函数统一画出 */

    /* 第一行: 心率 / 血氧 / 体温 */
    dash_hud_panel(&r_hr, DASH_COL_HR);
    LCD_WriteString((uint16_t)(r_hr.x + 8U), (uint16_t)(r_hr.y + 6U),
                    "01 HR", DASH_COL_HR, DASH_COL_CARD, 1U);
    dash_write_right((uint16_t)(r_hr.x + r_hr.w - 8U),
                     (uint16_t)(r_hr.y + 6U), "BPM",
                     DASH_COL_LABEL, DASH_COL_CARD, 1U);
    LCD_WriteString((uint16_t)(r_hr.x + 9U),
                    (uint16_t)(r_hr.y + r_hr.h - 10U),
                    "MAX30102", DASH_COL_LABEL, DASH_COL_CARD, 1U);

    dash_hud_panel(&r_spo2, DASH_COL_SPO2);
    LCD_WriteString((uint16_t)(r_spo2.x + 8U), (uint16_t)(r_spo2.y + 6U),
                    "02 SPO2", DASH_COL_SPO2, DASH_COL_CARD, 1U);
    dash_write_right((uint16_t)(r_spo2.x + r_spo2.w - 8U),
                     (uint16_t)(r_spo2.y + 6U), "%",
                     DASH_COL_LABEL, DASH_COL_CARD, 1U);
    LCD_WriteString((uint16_t)(r_spo2.x + 9U),
                    (uint16_t)(r_spo2.y + r_spo2.h - 10U),
                    "MAX30102", DASH_COL_LABEL, DASH_COL_CARD, 1U);

    dash_hud_panel(&r_body, DASH_COL_BODY);
    LCD_WriteString((uint16_t)(r_body.x + 8U), (uint16_t)(r_body.y + 6U),
                    "03 BODY", DASH_COL_BODY, DASH_COL_CARD, 1U);
    dash_write_right((uint16_t)(r_body.x + r_body.w - 8U),
                     (uint16_t)(r_body.y + 6U), "C",
                     DASH_COL_LABEL, DASH_COL_CARD, 1U);
    LCD_WriteString((uint16_t)(r_body.x + 9U),
                    (uint16_t)(r_body.y + r_body.h - 10U),
                    "NTC PROBE", DASH_COL_LABEL, DASH_COL_CARD, 1U);

    /* 波形主轨: 通道标识 / 采样参数 / 接触状态 (状态由 WaveBegin/Flat 刷新) */
    dash_hud_panel(&r_wave, DASH_COL_HR);
    LCD_WriteString((uint16_t)(r_wave.x + 6U), (uint16_t)(r_wave.y + 6U),
                    "PPG WAVE", DASH_COL_HR, DASH_COL_CARD, 1U);

    LCD_DrawHLine((uint16_t)(r_wave.x + 55U), (uint16_t)(r_wave.y + 10U),
                  10U, DASH_COL_SPO2);
    LCD_WriteString((uint16_t)(r_wave.x + 70U), (uint16_t)(r_wave.y + 6U),
                    "IR", DASH_COL_SPO2, DASH_COL_CARD, 1U);

    LCD_WriteString((uint16_t)(r_wave.x + 150U), (uint16_t)(r_wave.y + 6U),
                    "50HZ 4S 200PT", DASH_COL_LABEL, DASH_COL_CARD, 1U);
    draw_plot_area(plot_x, plot_y, plot_w, plot_h);

    /* 环境温湿度条 */
    dash_hud_panel(&r_env, DASH_COL_ENV);
    LCD_WriteString((uint16_t)(r_env.x + 6U), (uint16_t)(r_env.y + 5U),
                    "INDOOR ENV", DASH_COL_ENV, DASH_COL_CARD, 1U);
    dash_write_right((uint16_t)(r_env.x + r_env.w - 6U),
                     (uint16_t)(r_env.y + 5U), "AHT20",
                     DASH_COL_LABEL, DASH_COL_CARD, 1U);
    LCD_DrawVLine((uint16_t)(r_env.x + 72U),
                  (uint16_t)(r_env.y + 16U), 20U, DASH_COL_BORDER);

    /* 报警状态卡: 标题静态, 三个状态芯片由 Dashboard_DrawAlarmStatus 刷新 */
    dash_hud_panel(&r_alarm, DASH_COL_BODY);
    LCD_WriteString((uint16_t)(r_alarm.x + 6U), (uint16_t)(r_alarm.y + 5U),
                    "ALARM OUTPUT", DASH_COL_BODY, DASH_COL_CARD, 1U);
    dash_write_right((uint16_t)(r_alarm.x + r_alarm.w - 6U),
                     (uint16_t)(r_alarm.y + 5U), "GPIO",
                     DASH_COL_LABEL, DASH_COL_CARD, 1U);
}

/* ------------------------------------------------------------------ */
/*  顶栏                                                                */
/* ------------------------------------------------------------------ */

void Dashboard_DrawWifiAt(uint16_t battery_x, uint16_t y, uint8_t state, uint16_t bg)
{
    const char *text;
    uint16_t color;

    if (state == DASH_WIFI_CONNECTED)
    {
        text  = "WIFI OK";
        color = DASH_COL_WIFI_OK;
    }
    else if (state == DASH_WIFI_CONNECTING)
    {
        text  = "WIFI...";
        color = DASH_COL_WIFI_WAIT;
    }
    else
    {
        text  = "WIFI --";
        color = DASH_COL_LABEL;
    }

    /* 与时钟页一致: 3 根信号柱 + 7 字符文本, 整块宽 57px */
    uint16_t field_x = (uint16_t)(battery_x - 65U);
    LCD_DrawFillRect(field_x, (uint16_t)(y - 1U), DASH_WIFI_W, 10U, bg);
    LCD_DrawFillRect((uint16_t)(field_x + 2U), (uint16_t)(y + 4U),
                     2U, 3U, color);
    LCD_DrawFillRect((uint16_t)(field_x + 5U), (uint16_t)(y + 2U),
                     2U, 5U, color);
    LCD_DrawFillRect((uint16_t)(field_x + 8U), y,
                     2U, 7U, color);
    LCD_WriteString((uint16_t)(field_x + 14U), y, text, color, bg, 1U);
}

void Dashboard_DrawWifi(uint8_t state)
{
    if (state == cache_wifi_state) return;
    cache_wifi_state = state;
    Dashboard_DrawWifiAt(bat_x, bat_y, state, DASH_COL_CARD);
}

/* 电池框内的 6x6 闪电位图 ('#' 处画点), 居中放在 14x6 的内部区域 */
static const char *const charge_bolt_bmp[6] = {
    "...##.",
    "..##..",
    "####..",
    "...##.",
    "..##..",
    ".#...."
};

void Dashboard_DrawBatteryAt(uint16_t x, uint16_t y, uint8_t pct, bool charging,
                             uint16_t frame_col, uint16_t bg)
{
    if (pct > 100U) pct = 100U;

    /* 整块状态区先清背景, 百分比/闪电/电量条切换时不会留残影 */
    LCD_DrawFillRect(x, (uint16_t)(y - 1U), STATUS_BAT_FIELD_W, 10U, bg);

    /* 电池外框 + 正极凸起 */
    LCD_DrawRect(x, y, 16, 8, frame_col);
    LCD_DrawFillRect((uint16_t)(x + 16U), (uint16_t)(y + 3U), 2, 3, frame_col);

    if (charging)
    {
        /* 充电中: 不显示百分比和电量条, 框内画黄色闪电 */
        uint16_t bmp_x = (uint16_t)(x + 5U);
        uint16_t bmp_y = (uint16_t)(y + 1U);

        for (uint8_t row = 0; row < 6U; row++)
        {
            for (uint8_t col = 0; col < 6U; col++)
            {
                if (charge_bolt_bmp[row][col] == '#')
                {
                    LCD_DrawPixel((uint16_t)(bmp_x + col), (uint16_t)(bmp_y + row),
                                  ST7789V_YELLOW);
                }
            }
        }
        return;
    }

    /* 非充电: 按电量填充内部电量条 */
    if (pct > 0U)
    {
        uint16_t fill_w = (uint16_t)(14U * pct / 100U);
        if (fill_w == 0U) fill_w = 1U;
        LCD_DrawFillRect((uint16_t)(x + 1U), (uint16_t)(y + 1U), fill_w, 6,
                         (pct < 20U) ? ST7789V_RED : ST7789V_GREEN);
    }

    char buf[8];
    snprintf(buf, sizeof(buf), "%u%%", (unsigned)pct);
    LCD_WriteString((uint16_t)(x + 22U), y, buf, frame_col, bg, 1);
}

void Dashboard_DrawBattery(uint8_t pct, bool charging)
{
    uint8_t charge_now = charging ? 1U : 0U;

    /* 充电中百分比被隐藏, 百分比变化不必反复清空重画闪电;
       退出充电时 charge 状态变化会强制重画最新百分比 */
    if (charging)
    {
        if (cache_bat_charge == 1U) return;
    }
    else if (cache_bat_charge == 0U && cache_bat_pct == pct)
    {
        return;
    }

    cache_bat_pct    = pct;
    cache_bat_charge = charge_now;

    Dashboard_DrawBatteryAt(bat_x, bat_y, pct, charging,
                            DASH_COL_LABEL, DASH_COL_CARD);
}

/* ------------------------------------------------------------------ */
/*  数值卡                                                              */
/* ------------------------------------------------------------------ */

void Dashboard_DrawVitals(float bpm, float spo2, bool valid)
{
    char buf[16];

    if (valid && bpm > 20.0f && bpm < 250.0f)
        snprintf(buf, sizeof(buf), "%d", (int)(bpm + 0.5f));
    else
        strcpy(buf, "--");
    draw_field((uint16_t)(r_hr.x + 9U), (uint16_t)(r_hr.y + 15U), 64U, 3U,
               buf, cache_hr,
               valid ? DASH_COL_HR : DASH_COL_LABEL, DASH_COL_CARD);

    if (valid && spo2 > 50.0f && spo2 <= 100.0f)
        snprintf(buf, sizeof(buf), "%d", (int)(spo2 + 0.5f));
    else
        strcpy(buf, "--");
    draw_field((uint16_t)(r_spo2.x + 9U), (uint16_t)(r_spo2.y + 15U), 64U, 3U,
               buf, cache_spo2,
               valid ? DASH_COL_SPO2 : DASH_COL_LABEL, DASH_COL_CARD);
}

void Dashboard_DrawBodyTemp(float temp, bool valid)
{
    char buf[16];
    if (valid)
    {
        (void)fx_format_float(buf, sizeof(buf), temp, 1U);
    }
    else
    {
        strcpy(buf, "--.-");
    }

    draw_field((uint16_t)(r_body.x + 9U), (uint16_t)(r_body.y + 15U), 82U, 3U,
               buf, cache_body,
               valid ? DASH_COL_BODY : DASH_COL_LABEL, DASH_COL_CARD);
}

void Dashboard_DrawEnv(float temp, float humidity)
{
    char num[12];
    char buf[16];

    (void)fx_format_float(num, sizeof(num), temp, 1U);
    (void)snprintf(buf, sizeof(buf), "%sC", num);
    draw_field((uint16_t)(r_env.x + 6U), (uint16_t)(r_env.y + 17U),
               64U, 2U, buf, cache_env_t,
               DASH_COL_ENV, DASH_COL_CARD);

    /* 窄列使用整数百分比, 避免 100.0% / 52.1% 越过分隔线 */
    (void)fx_format_float(num, sizeof(num), humidity, 0U);
    (void)snprintf(buf, sizeof(buf), "%s%%", num);
    draw_field((uint16_t)(r_env.x + 79U), (uint16_t)(r_env.y + 17U),
               42U, 2U, buf, cache_env_h,
               DASH_COL_SPO2, DASH_COL_CARD);
}

/* ------------------------------------------------------------------ */
/*  曲线                                                                */
/* ------------------------------------------------------------------ */

/* 波形绘制状态: 增量绘制 —— 每帧只画新增的那一段, 不清屏, 所以不会闪 */
static int32_t  wave_fs    = 1500;   /* 本次扫描的半量程 (LSB): 由上层按峰值自适应后传入 */
static uint16_t wave_drawn;          /* 已绘制到的点数 */
static uint16_t wave_px, wave_py;    /* 上一段终点像素, 用于连线 */

/** @brief 交流值 -> 像素 y (按本次扫描的固定量程换算, 超界裁到绘图区内) */
static uint16_t wave_y(int32_t ac)
{
    const int32_t mid  = (int32_t)plot_y + (int32_t)plot_h / 2;
    const int32_t half = ((int32_t)plot_h / 2) - 1;
    const int32_t y_hi = (int32_t)plot_y + 1;
    const int32_t y_lo = (int32_t)plot_y + (int32_t)plot_h - 2;

    int32_t y = mid - ac * half / wave_fs;
    if (y < y_hi) y = y_hi;
    if (y > y_lo) y = y_lo;
    return (uint16_t)y;
}

/** @brief 刷新波形卡右侧的手指接触/采样状态 (仅状态变化时重绘) */
static void dash_draw_wave_state(uint8_t live)
{
    const char *state_text = live ? "LIVE" : "NO FINGER";
    uint16_t color = live ? DASH_COL_ENV : DASH_COL_BODY;
    uint16_t field_x;

    if (cache_wave_live == live)
    {
        return;
    }
    cache_wave_live = live;

    /* 右侧固定 66px 状态字段, 与中部采样参数保留间隔 */
    field_x = (uint16_t)(r_wave.x + r_wave.w - 6U - 66U);
    LCD_DrawFillRect(field_x, (uint16_t)(r_wave.y + 4U),
                     66U, 12U, DASH_COL_CARD);
    dash_write_right((uint16_t)(r_wave.x + r_wave.w - 6U),
                     (uint16_t)(r_wave.y + 6U), state_text,
                     color, DASH_COL_CARD, 1U);
}

void Dashboard_WaveBegin(int32_t ac_full_scale)
{
    dash_draw_wave_state(1U);
    draw_plot_area(plot_x, plot_y, plot_w, plot_h);

    if (ac_full_scale < 100) ac_full_scale = 100;   /* 下限: 太小会把噪声放大成满屏 */
    wave_fs    = ac_full_scale;
    wave_drawn = 0U;
    wave_px    = plot_x;
    wave_py    = (uint16_t)(plot_y + plot_h / 2);
}

void Dashboard_WaveAppend(const int16_t *buf, uint16_t len)
{
    if (buf == NULL || len == 0U) return;
    if (len > DASH_WAVE_SAMPLES) len = DASH_WAVE_SAMPLES;
    if (len <= wave_drawn)       return;            /* 没有新点 (或未 Begin), 不重复画 */

    uint16_t i = wave_drawn;
    if (i == 0U)
    {
        wave_px = plot_x;
        wave_py = wave_y(buf[0]);
        LCD_DrawPixel(wave_px, wave_py, DASH_COL_SPO2);
        i = 1U;
    }

    for (; i < len; i++)
    {
        uint16_t x = (uint16_t)(plot_x + (uint32_t)i * (uint32_t)(plot_w - 1U) / (DASH_WAVE_SAMPLES - 1U));
        uint16_t y = wave_y(buf[i]);
        plot_segment(wave_px, wave_py, x, y, DASH_COL_SPO2);
        wave_px = x;
        wave_py = y;
    }
    wave_drawn = len;
}

void Dashboard_WaveFlat(void)
{
    dash_draw_wave_state(0U);
    draw_plot_area(plot_x, plot_y, plot_w, plot_h);

    /* 居中一条平直线: 没有接触就没有脉搏, 波形只能是平的 */
    uint16_t y = (uint16_t)(plot_y + plot_h / 2U);
    LCD_DrawHLine(plot_x, y, plot_w, DASH_COL_SPO2);

    wave_drawn = 0U;                 /* 下一次有数据时从最左边重新画 */
    wave_px    = plot_x;
    wave_py    = y;
}

/* ------------------------------------------------------------------ */
/*  报警状态卡 (底部横向芯片)                                            */
/* ------------------------------------------------------------------ */

#define ALARM_CHIP_GAP      5U
#define ALARM_CHIP_DX       6U
#define ALARM_CHIP_DY       15U
#define ALARM_CHIP_H        22U

/**
 * @brief 画一个报警输出芯片: 上行名称, 下行 ON/OFF
 * @param index 0=RED, 1=YELLOW, 2=BEEP
 */
static void draw_alarm_chip(uint8_t index, const char *label, bool on,
                            uint16_t color_on)
{
    uint16_t inner_w = (uint16_t)(r_alarm.w - 2U * ALARM_CHIP_DX);
    uint16_t chip_w = (uint16_t)((inner_w - 2U * ALARM_CHIP_GAP) / 3U);
    uint16_t x = (uint16_t)(r_alarm.x + ALARM_CHIP_DX +
                            index * (chip_w + ALARM_CHIP_GAP));
    uint16_t y = (uint16_t)(r_alarm.y + ALARM_CHIP_DY);
    uint16_t edge = on ? color_on : DASH_COL_BORDER;
    uint16_t text_col = on ? color_on : DASH_COL_LABEL;
    const char *state = on ? "ON" : "OFF";
    uint16_t label_x;
    uint16_t state_x;

    LCD_DrawFillRect(x, y, chip_w, ALARM_CHIP_H, DASH_COL_INNER);
    LCD_DrawRect(x, y, chip_w, ALARM_CHIP_H, edge);

    label_x = (uint16_t)(x + (chip_w - dash_text_width(label, 1U)) / 2U);
    state_x = (uint16_t)(x + (chip_w - dash_text_width(state, 1U)) / 2U);

    LCD_WriteString(label_x, (uint16_t)(y + 3U), label,
                    DASH_COL_LABEL, DASH_COL_INNER, 1U);
    LCD_WriteString(state_x, (uint16_t)(y + 12U), state,
                    text_col, DASH_COL_INNER, 1U);
}

void Dashboard_DrawAlarmStatus(bool red_on, bool yellow_on, bool beep_on)
{
    /* 三状态都没变 → 不重绘 */
    uint8_t r = red_on     ? 1U : 0U;
    uint8_t y = yellow_on   ? 1U : 0U;
    uint8_t b = beep_on     ? 1U : 0U;
    if (r == cache_alarm_red && y == cache_alarm_yellow && b == cache_alarm_beep) return;

    cache_alarm_red     = r;
    cache_alarm_yellow   = y;
    cache_alarm_beep     = b;

    draw_alarm_chip(0U, "RED",  red_on,    ST7789V_RED);
    draw_alarm_chip(1U, "YEL",  yellow_on, DASH_COL_BODY);
    draw_alarm_chip(2U, "BEEP", beep_on,   DASH_COL_SPO2);
}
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
#include <stdio.h>
#include <string.h>

/** 屏幕矩形 */
typedef struct {
    uint16_t x, y, w, h;
} Rect_t;

/* 波形纵轴量程: 每次扫描由上层按峰值自适应 (见 DashMgr_FeedPpg),
   这里只保留一个默认值, 供静态框架/首次绘制使用 */

static uint16_t sw, sh;                       /* 当前屏幕尺寸 */
static Rect_t r_hr, r_spo2, r_body;           /* 第一行三卡 */
static Rect_t r_wave, r_env, r_rec;           /* 波形卡 / 底部两卡 */
static uint16_t plot_x, plot_y, plot_w, plot_h;  /* 波形绘图区 */
static uint16_t tr_x, tr_y, tr_w, tr_h;          /* 体温趋势绘图区 */
static uint16_t bat_x, bat_y;                    /* 电池图标原点 */

/* 右上角状态区尺寸: WiFi 文本固定 7 个字符 (6x8 字模) */
#define STATUS_WIFI_FIELD_W   42U
#define STATUS_WIFI_GAP       8U
#define STATUS_BAT_FIELD_W    46U

/* 文本缓存: 内容不变则不重绘, 同时充当"当前已显示值" */
static char cache_time[16], cache_date[16];
static char cache_hr[16], cache_spo2[16], cache_body[16];
static char cache_env_t[16], cache_env_h[16];
static uint8_t cache_wifi_state = 0xFFU;
static uint8_t cache_bat_pct    = 0xFFU;
static uint8_t cache_bat_charge = 0xFFU;

/* ------------------------------------------------------------------ */
/*  内部工具                                                            */
/* ------------------------------------------------------------------ */

/** 画卡片底 + 描边 */
static void card_frame(const Rect_t *r)
{
    LCD_DrawFillRect(r->x, r->y, r->w, r->h, DASH_COL_CARD);
    LCD_DrawRect(r->x, r->y, r->w, r->h, DASH_COL_BORDER);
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

void Dashboard_Init(void)
{
    sw = LCD_GetWidth();
    sh = LCD_GetHeight();

    const uint16_t m = 6, gap = 6;
    const uint16_t row1_y = 30, row1_h = 54;
    const uint16_t cw = (uint16_t)((sw - 2U * m - 2U * gap) / 3U);

    r_hr.x   = m;                   r_hr.y   = row1_y;
    r_hr.w   = cw;                  r_hr.h   = row1_h;
    r_spo2.x = (uint16_t)(m + cw + gap);      r_spo2.y = row1_y;
    r_spo2.w = cw;                  r_spo2.h = row1_h;
    r_body.x = (uint16_t)(m + 2U * (cw + gap)); r_body.y = row1_y;
    r_body.w = cw;                  r_body.h = row1_h;

    const uint16_t row2_y = (uint16_t)(row1_y + row1_h + 4U);
    r_wave.x = m;                   r_wave.y = row2_y;
    r_wave.w = (uint16_t)(sw - 2U * m);       r_wave.h = 84;
    plot_x = (uint16_t)(r_wave.x + 6);
    plot_y = (uint16_t)(r_wave.y + 16);
    plot_w = (uint16_t)(r_wave.w - 12);
    plot_h = (uint16_t)(r_wave.h - 22);

    const uint16_t row3_y = (uint16_t)(row2_y + r_wave.h + 4U);
    const uint16_t hw = (uint16_t)((sw - 2U * m - gap) / 2U);
    const uint16_t row3_h = (uint16_t)(sh - 6U - row3_y);

    r_env.x = m;                            r_env.y = row3_y;
    r_env.w = hw;                           r_env.h = row3_h;
    r_rec.x = (uint16_t)(m + hw + gap);     r_rec.y = row3_y;
    r_rec.w = hw;                           r_rec.h = row3_h;

    tr_x = (uint16_t)(r_rec.x + 6);
    tr_y = (uint16_t)(r_rec.y + 16);
    tr_w = (uint16_t)(r_rec.w - 12);
    tr_h = (uint16_t)(r_rec.h - 22);

    bat_x = (uint16_t)(sw - 52);
    bat_y = 9;

    /* 清空文本缓存, 强制后续首帧绘制 */
    cache_time[0] = cache_date[0] = '\0';
    cache_hr[0] = cache_spo2[0] = cache_body[0] = '\0';
    cache_env_t[0] = cache_env_h[0] = '\0';
    cache_wifi_state = 0xFFU;
    cache_bat_pct    = 0xFFU;
    cache_bat_charge = 0xFFU;

    LCD_Clear(DASH_COL_BG);
    LCD_DrawHLine(0, 25, sw, DASH_COL_BORDER);

    /* WiFi / 电池状态区由 DashMgr_Redraw 调用对应绘制函数统一画出 */

    /* 第一行: 心率 / 血氧 / 体温 */
    card_frame(&r_hr);
    LCD_WriteString((uint16_t)(r_hr.x + 6), (uint16_t)(r_hr.y + 5), "HR",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);
    LCD_WriteString((uint16_t)(r_hr.x + r_hr.w - 24),
                    (uint16_t)(r_hr.y + r_hr.h - 10), "bpm",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);

    card_frame(&r_spo2);
    LCD_WriteString((uint16_t)(r_spo2.x + 6), (uint16_t)(r_spo2.y + 5), "SpO2",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);
    LCD_WriteString((uint16_t)(r_spo2.x + r_spo2.w - 12),
                    (uint16_t)(r_spo2.y + r_spo2.h - 10), "%",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);

    card_frame(&r_body);
    LCD_WriteString((uint16_t)(r_body.x + 6), (uint16_t)(r_body.y + 5), "BODY",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);
    LCD_WriteString((uint16_t)(r_body.x + r_body.w - 12),
                    (uint16_t)(r_body.y + r_body.h - 10), "C",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);

    /* 波形卡 */
    card_frame(&r_wave);
    LCD_WriteString((uint16_t)(r_wave.x + 6), (uint16_t)(r_wave.y + 4), "PPG WAVE (IR)  4s",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);
    draw_plot_area(plot_x, plot_y, plot_w, plot_h);

    /* 环境温湿度卡 */
    card_frame(&r_env);
    LCD_WriteString((uint16_t)(r_env.x + 6), (uint16_t)(r_env.y + 4), "ENV",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);
    LCD_WriteString((uint16_t)(r_env.x + 72), (uint16_t)(r_env.y + 20), "C",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);
    LCD_WriteString((uint16_t)(r_env.x + 72), (uint16_t)(r_env.y + 42), "%",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);

    /* 体温记录趋势卡 */
    card_frame(&r_rec);
    LCD_WriteString((uint16_t)(r_rec.x + 6), (uint16_t)(r_rec.y + 4), "BODY TEMP REC",
                    DASH_COL_LABEL, DASH_COL_CARD, 1);
    draw_plot_area(tr_x, tr_y, tr_w, tr_h);
}

/* ------------------------------------------------------------------ */
/*  顶栏                                                                */
/* ------------------------------------------------------------------ */

void Dashboard_DrawTime(uint8_t hour, uint8_t minute, uint8_t second)
{
    char buf[12];
    snprintf(buf, sizeof(buf), "%02u:%02u:%02u",
             (unsigned)hour, (unsigned)minute, (unsigned)second);

    draw_field(6, 5, 96, 2, buf, cache_time, ST7789V_WHITE, DASH_COL_BG);
}

void Dashboard_DrawDate(uint8_t year, uint8_t month, uint8_t day)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02u",
             (unsigned)(2000 + year), (unsigned)month, (unsigned)day);

    draw_field((uint16_t)((sw - 60) / 2), 9, 60, 1, buf, cache_date,
               DASH_COL_LABEL, DASH_COL_BG);
}

void Dashboard_DrawWifiAt(uint16_t battery_x, uint16_t y, uint8_t state, uint16_t bg)
{
    const char *text;
    uint16_t color;

    if (state == DASH_WIFI_CONNECTED)
    {
        text  = "WiFi OK";
        color = DASH_COL_WIFI_OK;
    }
    else if (state == DASH_WIFI_CONNECTING)
    {
        text  = "WiFi...";
        color = DASH_COL_WIFI_WAIT;
    }
    else
    {
        text  = "WiFi --";
        color = DASH_COL_LABEL;
    }

    uint16_t field_x = (uint16_t)(battery_x - STATUS_WIFI_GAP - STATUS_WIFI_FIELD_W);
    LCD_DrawFillRect(field_x, (uint16_t)(y - 1U), STATUS_WIFI_FIELD_W, 10U, bg);
    LCD_WriteString(field_x, y, text, color, bg, 1);
}

void Dashboard_DrawWifi(uint8_t state)
{
    if (state == cache_wifi_state) return;
    cache_wifi_state = state;
    Dashboard_DrawWifiAt(bat_x, bat_y, state, DASH_COL_BG);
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
                            DASH_COL_LABEL, DASH_COL_BG);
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
    draw_field((uint16_t)(r_hr.x + 10), (uint16_t)(r_hr.y + 18), 60, 3, buf, cache_hr,
               valid ? DASH_COL_HR : DASH_COL_LABEL, DASH_COL_CARD);

    if (valid && spo2 > 50.0f && spo2 <= 100.0f)
        snprintf(buf, sizeof(buf), "%d", (int)(spo2 + 0.5f));
    else
        strcpy(buf, "--");
    draw_field((uint16_t)(r_spo2.x + 10), (uint16_t)(r_spo2.y + 18), 60, 3, buf, cache_spo2,
               valid ? DASH_COL_SPO2 : DASH_COL_LABEL, DASH_COL_CARD);
}

void Dashboard_DrawBodyTemp(float temp, bool valid)
{
    char buf[16];
    if (valid)
        snprintf(buf, sizeof(buf), "%.1f", temp);
    else
        strcpy(buf, "--");

    draw_field((uint16_t)(r_body.x + 8), (uint16_t)(r_body.y + 18), 74, 3, buf, cache_body,
               valid ? DASH_COL_BODY : DASH_COL_LABEL, DASH_COL_CARD);
}

void Dashboard_DrawEnv(float temp, float humidity)
{
    char buf[16];

    snprintf(buf, sizeof(buf), "T%.1f", temp);
    draw_field((uint16_t)(r_env.x + 8), (uint16_t)(r_env.y + 16), 62, 2, buf, cache_env_t,
               DASH_COL_ENV, DASH_COL_CARD);

    snprintf(buf, sizeof(buf), "H%.1f", humidity);
    draw_field((uint16_t)(r_env.x + 8), (uint16_t)(r_env.y + 38), 62, 2, buf, cache_env_h,
               DASH_COL_ENV, DASH_COL_CARD);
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

void Dashboard_WaveBegin(int32_t ac_full_scale)
{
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
    draw_plot_area(plot_x, plot_y, plot_w, plot_h);

    /* 居中一条平直线: 没有接触就没有脉搏, 波形只能是平的 */
    uint16_t y = (uint16_t)(plot_y + plot_h / 2U);
    LCD_DrawHLine(plot_x, y, plot_w, DASH_COL_SPO2);

    wave_drawn = 0U;                 /* 下一次有数据时从最左边重新画 */
    wave_px    = plot_x;
    wave_py    = y;
}

void Dashboard_DrawTempTrend(const float *hist, uint8_t count)
{
    draw_plot_area(tr_x, tr_y, tr_w, tr_h);

    if (hist == NULL || count < 2U) return;
    if (count > DASH_REC_POINTS) count = DASH_REC_POINTS;

    /* 自适应量程: 上下各留 0.3°C, 最小跨度 1°C, 曲线才不会贴边或抖成锯齿 */
    float vmin = hist[0], vmax = hist[0];
    for (uint8_t i = 1; i < count; i++)
    {
        if (hist[i] < vmin) vmin = hist[i];
        if (hist[i] > vmax) vmax = hist[i];
    }
    vmin -= 0.3f;
    vmax += 0.3f;
    if (vmax - vmin < 1.0f)
    {
        float mid = (vmin + vmax) * 0.5f;
        vmin = mid - 0.5f;
        vmax = mid + 0.5f;
    }
    const float span = vmax - vmin;

    const int32_t y_lo = (int32_t)tr_y + (int32_t)tr_h - 2;
    const int32_t y_hi = (int32_t)tr_y + 1;

    uint16_t prev_x = (uint16_t)(tr_x + 1);
    int32_t  prev_y = y_lo - (int32_t)((hist[0] - vmin) / span * (float)(y_lo - y_hi));
    if (prev_y < y_hi) prev_y = y_hi;
    if (prev_y > y_lo) prev_y = y_lo;
    LCD_DrawPixel(prev_x, (uint16_t)prev_y, DASH_COL_TREND);

    for (uint8_t i = 1; i < count; i++)
    {
        uint16_t x = (uint16_t)(tr_x + 1U + (uint32_t)i * (uint32_t)(tr_w - 3U) / (DASH_REC_POINTS - 1U));
        int32_t  y = y_lo - (int32_t)((hist[i] - vmin) / span * (float)(y_lo - y_hi));
        if (y < y_hi) y = y_hi;
        if (y > y_lo) y = y_lo;

        plot_segment(prev_x, (uint16_t)prev_y, x, (uint16_t)y, DASH_COL_TREND);
        prev_x = x;
        prev_y = y;
    }
}

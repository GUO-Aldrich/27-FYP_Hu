/**
 * @file    ui_manager.c
 * @brief   UI 页面管理器实现
 *
 * 将原先 main.c 里散落的 UI_Page_t 枚举、按键 prev 变量、页面切换 if/else、
 * 以及 ClockUI_Draw / EspUI_Draw 两个小函数统一收拢到这里。
 */
#include "ui_manager.h"
#include "app_config.h"
#include "key.h"
#include "st7789v.h"
#include "dash_manager.h"
#include "rtc_ui.h"
#include "esp_ui.h"
#include "sysinfo.h"

static const UI_Page_t page_order[] = {
    UI_PAGE_CLOCK,
    UI_PAGE_HEALTH,
    UI_PAGE_ESP,
    UI_PAGE_SYSINFO,
};
#define NUM_PAGES (sizeof(page_order) / sizeof(page_order[0]))

static UI_Page_t current_page = UI_PAGE_CLOCK;
static uint8_t keyB_prev = 0U;
static uint8_t keyC_prev = 0U;

static UI_Page_t page_prev(UI_Page_t p)
{
    for (size_t i = 0; i < NUM_PAGES; i++)
        if (page_order[i] == p)
            return page_order[(i + NUM_PAGES - 1) % NUM_PAGES];
    return page_order[0];
}

static UI_Page_t page_next(UI_Page_t p)
{
    for (size_t i = 0; i < NUM_PAGES; i++)
        if (page_order[i] == p)
            return page_order[(i + 1) % NUM_PAGES];
    return page_order[0];
}

static void ClockUI_Draw(void)
{
    /* 时钟页已在 RTC_LCD_Init() 内绘制自己的 HUD 按键条和页码 */
    RTC_LCD_Init();
}

static void EspUI_Draw(void)
{
    EspUI_Init();
}

static void SysUI_Draw(void)
{
    SysUI_Init();
}

/* ------------------------------------------------------------------ */
/*  开机 ECG 描线动画 (方案 A)                                          */
/*                                                                     */
/*  全部使用 LCD 基础图元与已链接的 6x8 字库, 不使用位图/帧缓冲。        */
/*  描线结束/进度满格后整体切换为绿色完成态, 保持 1s; 任意按键可跳过。  */
/*  UiMgr_Init 会同步按键基线, 避免跳过用的 B/C 键在首帧被误判切页。      */
/* ------------------------------------------------------------------ */

#define BOOT_COL_BG          0x08C4U
#define BOOT_COL_PANEL       0x0926U
#define BOOT_COL_INNER       0x00A3U
#define BOOT_COL_LINE        0x1A0AU
#define BOOT_COL_MUTED       0x7CF5U
#define BOOT_COL_WHITE       0xEFDFU
#define BOOT_COL_PINK        0xFA6FU
#define BOOT_COL_CYAN        0x273FU
#define BOOT_COL_AMBER       0xFE07U
#define BOOT_COL_GREEN       0x47F1U

#define BOOT_PANEL_X         24U
#define BOOT_PANEL_Y         26U
#define BOOT_PANEL_W         272U
#define BOOT_PANEL_H         188U

#define BOOT_TITLE_X         76U
#define BOOT_TITLE_Y         56U
#define BOOT_TITLE_LEN       14U

#define BOOT_PLOT_X          40U
#define BOOT_PLOT_Y          92U
#define BOOT_PLOT_W          240U
#define BOOT_PLOT_H          46U
#define BOOT_PLOT_CY         118U

#define BOOT_STATUS_X        40U
#define BOOT_STATUS_Y        148U
#define BOOT_BAR_X           40U
#define BOOT_BAR_Y           164U
#define BOOT_BAR_W           238U
#define BOOT_SEG_NUM         24U
#define BOOT_SEG_W           8U
#define BOOT_SEG_GAP         2U

#define BOOT_FOOTER_Y        180U

#define BOOT_TITLE_MS        380U
#define BOOT_TRACE_START_MS  360U
#define BOOT_TRACE_MS       1300U
#define BOOT_DONE_HOLD_MS   1000U
/* 兜底超时: 正常时序为 TRACE_START + TRACE + DONE_HOLD, 额外留 500ms */
#define BOOT_FAILSAFE_MS    (BOOT_TRACE_START_MS + BOOT_TRACE_MS + \
                             BOOT_DONE_HOLD_MS + 500U)

#define BOOT_ECG_PERIOD      76U

/* 一个 P-Q-R-S-T 周期的整数波形偏移 (正值向下), 放在 Flash */
static const int8_t boot_ecg_lut[BOOT_ECG_PERIOD] = {
      0,   0,   0,   0,   0,   0,   0,   0,  -1,  -2,  -3,  -3,
     -2,  -1,  -1,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,  -2,  -1,   2,   2,   7,  15,   4,  -4,  -5,
     -1,   1,   0,   0,   0,   0,   0,   0,   0,   0,   0,  -1,
     -1,  -2,  -3,  -4,  -4,  -4,  -3,  -2,  -1,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0
};

static uint8_t boot_key_any(void)
{
    Key_Scan();
    return (uint8_t)(Key_IsPressed(KEY_A) ||
                     Key_IsPressed(KEY_B) ||
                     Key_IsPressed(KEY_C));
}

static void boot_draw_corners(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                              uint16_t color)
{
    LCD_DrawHLine(x, y, 8U, color);
    LCD_DrawVLine(x, y, 8U, color);
    LCD_DrawHLine((uint16_t)(x + w - 8U), (uint16_t)(y + h - 1U), 8U, color);
    LCD_DrawVLine((uint16_t)(x + w - 1U), (uint16_t)(y + h - 8U), 8U, color);
}

static void boot_draw_percent(uint8_t percent, uint16_t color)
{
    char text[5];
    uint16_t x;

    text[0] = (percent >= 100U) ? '1' : ' ';
    text[1] = (percent >= 10U) ? (char)('0' + (percent / 10U) % 10U) : ' ';
    text[2] = (char)('0' + percent % 10U);
    text[3] = '%';
    text[4] = '\0';

    /* 4 个 size1 字符宽 24px, 右缘与进度条对齐 (x=278) */
    x = (uint16_t)(BOOT_BAR_X + BOOT_BAR_W - 24U);
    LCD_DrawFillRect((uint16_t)(x - 4U), (uint16_t)(BOOT_FOOTER_Y - 2U),
                     30U, 12U, BOOT_COL_PANEL);
    LCD_WriteString(x, BOOT_FOOTER_Y, text, color,
                    BOOT_COL_PANEL, 1U);
}

static void boot_draw_status(uint8_t stage)
{
    const char *text;
    uint16_t color;

    switch (stage)
    {
    case 1U:
        text = "SENSOR BUS ...";
        color = BOOT_COL_AMBER;
        break;
    case 2U:
        text = "WAVE CHANNEL ..";
        color = BOOT_COL_CYAN;
        break;
    case 3U:
        text = "SYSTEM READY";
        color = BOOT_COL_GREEN;
        break;
    default:
        text = "STARTING...";
        color = BOOT_COL_MUTED;
        break;
    }

    LCD_DrawFillRect(BOOT_STATUS_X, (uint16_t)(BOOT_STATUS_Y - 2U),
                     104U, 12U, BOOT_COL_PANEL);
    LCD_WriteString(BOOT_STATUS_X, BOOT_STATUS_Y, text, color,
                    BOOT_COL_PANEL, 1U);
}

/**
 * @brief 进度满格后的统一绿色完成态
 * @note  直接在原粉色/青色像素上重画同坐标内容, 不清整屏, 避免白闪。
 */
static void boot_render_complete(const char *title)
{
    uint16_t prev_y = BOOT_PLOT_CY;

    LCD_DrawRect(BOOT_PANEL_X, BOOT_PANEL_Y, BOOT_PANEL_W, BOOT_PANEL_H,
                 BOOT_COL_GREEN);
    boot_draw_corners(BOOT_PANEL_X, BOOT_PANEL_Y, BOOT_PANEL_W, BOOT_PANEL_H,
                      BOOT_COL_GREEN);

    for (uint8_t i = 0U; i < BOOT_TITLE_LEN; i++)
    {
        LCD_WriteChar((uint16_t)(BOOT_TITLE_X + i * 12U), BOOT_TITLE_Y,
                      title[i], BOOT_COL_GREEN, BOOT_COL_PANEL, 2U);
    }

    /* 用绿色波形覆盖原青色波形 */
    for (uint16_t x = 0U; x < BOOT_PLOT_W; x++)
    {
        int16_t offset = boot_ecg_lut[x % BOOT_ECG_PERIOD];
        uint16_t y = (uint16_t)(BOOT_PLOT_CY + offset);
        uint16_t top = (prev_y < y) ? prev_y : y;
        uint16_t bottom = (prev_y > y) ? prev_y : y;

        LCD_DrawVLine((uint16_t)(BOOT_PLOT_X + x), top,
                      (uint16_t)(bottom - top + 1U), BOOT_COL_GREEN);
        prev_y = y;
    }

    for (uint8_t i = 0U; i < BOOT_SEG_NUM; i++)
    {
        uint16_t sx = (uint16_t)(BOOT_BAR_X +
                                 i * (BOOT_SEG_W + BOOT_SEG_GAP));
        LCD_DrawFillRect(sx, BOOT_BAR_Y, BOOT_SEG_W, 7U, BOOT_COL_GREEN);
    }

    LCD_DrawFillRect(BOOT_STATUS_X, (uint16_t)(BOOT_FOOTER_Y - 2U),
                     160U, 12U, BOOT_COL_PANEL);
    LCD_WriteString(BOOT_STATUS_X, BOOT_FOOTER_Y,
                    "STM32F103 PPG + ENV + WIFI",
                    BOOT_COL_GREEN, BOOT_COL_PANEL, 1U);

    boot_draw_status(3U);
    boot_draw_percent(100U, BOOT_COL_GREEN);
}

static void BootLogo_Play(void)
{
    static const char title[BOOT_TITLE_LEN + 1U] = "HEALTH STATION";
    uint32_t start_tick = HAL_GetTick();
    uint8_t title_drawn = 0U;
    uint16_t trace_x = 0U;
    uint16_t prev_y = BOOT_PLOT_CY;
    uint8_t seg_lit = 0U;
    uint8_t stage = 0xFFU;
    uint8_t percent = 0xFFU;
    uint8_t complete_shown = 0U;
    uint32_t complete_tick = 0U;

    LCD_Clear(BOOT_COL_BG);

    /* 外层 HUD 面板 */
    LCD_DrawFillRect(BOOT_PANEL_X, BOOT_PANEL_Y, BOOT_PANEL_W, BOOT_PANEL_H,
                     BOOT_COL_PANEL);
    LCD_DrawRect(BOOT_PANEL_X, BOOT_PANEL_Y, BOOT_PANEL_W, BOOT_PANEL_H,
                 BOOT_COL_LINE);
    boot_draw_corners(BOOT_PANEL_X, BOOT_PANEL_Y, BOOT_PANEL_W, BOOT_PANEL_H,
                      BOOT_COL_PINK);

    LCD_WriteString(36U, 36U, "BOOT / VITAL-OS", BOOT_COL_MUTED,
                    BOOT_COL_PANEL, 1U);
    LCD_WriteString(260U, 36U, "V1.0", BOOT_COL_MUTED,
                    BOOT_COL_PANEL, 1U);

    /* ECG 绘图区与网格 */
    LCD_DrawFillRect(BOOT_PLOT_X, BOOT_PLOT_Y, BOOT_PLOT_W, BOOT_PLOT_H,
                     BOOT_COL_INNER);
    LCD_DrawHLine(BOOT_PLOT_X, 103U, BOOT_PLOT_W, BOOT_COL_LINE);
    LCD_DrawHLine(BOOT_PLOT_X, 115U, BOOT_PLOT_W, BOOT_COL_LINE);
    LCD_DrawHLine(BOOT_PLOT_X, 126U, BOOT_PLOT_W, BOOT_COL_LINE);
    LCD_DrawRect(BOOT_PLOT_X, BOOT_PLOT_Y, BOOT_PLOT_W, BOOT_PLOT_H,
                 BOOT_COL_LINE);

    /* 分段进度条底色 */
    LCD_DrawFillRect(BOOT_BAR_X, BOOT_BAR_Y, BOOT_BAR_W, 7U, BOOT_COL_INNER);
    for (uint8_t i = 0U; i < BOOT_SEG_NUM; i++)
    {
        uint16_t sx = (uint16_t)(BOOT_BAR_X +
                                 i * (BOOT_SEG_W + BOOT_SEG_GAP));
        LCD_DrawFillRect(sx, BOOT_BAR_Y, BOOT_SEG_W, 7U, BOOT_COL_LINE);
    }

    LCD_WriteString(BOOT_STATUS_X, BOOT_FOOTER_Y,
                    "STM32F103 PPG + ENV + WIFI",
                    BOOT_COL_MUTED, BOOT_COL_PANEL, 1U);

    boot_draw_status(0U);
    boot_draw_percent(0U, BOOT_COL_PINK);

    while (1)
    {
        uint32_t elapsed = HAL_GetTick() - start_tick;
        uint8_t want_title;
        uint16_t target_x;
        uint8_t target_seg;
        uint8_t target_stage;
        uint8_t target_percent;

        if (boot_key_any() != 0U)
        {
            break;
        }

        /* 标题逐字显现, size2 每字 12px 宽 */
        want_title = (uint8_t)(elapsed / (BOOT_TITLE_MS / BOOT_TITLE_LEN));
        if (want_title > BOOT_TITLE_LEN)
        {
            want_title = BOOT_TITLE_LEN;
        }
        while (title_drawn < want_title)
        {
            LCD_WriteChar((uint16_t)(BOOT_TITLE_X +
                                     title_drawn * 12U),
                          BOOT_TITLE_Y, title[title_drawn],
                          BOOT_COL_WHITE, BOOT_COL_PANEL, 2U);
            title_drawn++;
        }

        /* ECG 描线 */
        if (elapsed < BOOT_TRACE_START_MS)
        {
            target_x = 0U;
        }
        else
        {
            uint32_t trace_elapsed = elapsed - BOOT_TRACE_START_MS;
            if (trace_elapsed >= BOOT_TRACE_MS)
            {
                target_x = BOOT_PLOT_W;
            }
            else
            {
                target_x = (uint16_t)((trace_elapsed * BOOT_PLOT_W) /
                                      BOOT_TRACE_MS);
            }
        }

        while (trace_x < target_x)
        {
            int16_t offset = boot_ecg_lut[trace_x % BOOT_ECG_PERIOD];
            uint16_t y = (uint16_t)(BOOT_PLOT_CY + offset);
            uint16_t top = (prev_y < y) ? prev_y : y;
            uint16_t bottom = (prev_y > y) ? prev_y : y;

            LCD_DrawVLine(trace_x + BOOT_PLOT_X, top,
                          (uint16_t)(bottom - top + 1U), BOOT_COL_CYAN);
            prev_y = y;
            trace_x++;
        }

        /* 进度条 + 百分比 */
        target_seg = (uint8_t)(trace_x / 10U);  /* 240/10 = 24 段 */
        if (target_seg > BOOT_SEG_NUM)
        {
            target_seg = BOOT_SEG_NUM;
        }
        while (seg_lit < target_seg)
        {
            uint16_t sx = (uint16_t)(BOOT_BAR_X +
                                     seg_lit * (BOOT_SEG_W + BOOT_SEG_GAP));
            LCD_DrawFillRect(sx, BOOT_BAR_Y, BOOT_SEG_W, 7U, BOOT_COL_PINK);
            seg_lit++;
        }

        target_percent = (uint8_t)(((uint16_t)trace_x * 100U) /
                                   BOOT_PLOT_W);
        if (target_percent != percent)
        {
            percent = target_percent;
            boot_draw_percent(percent, BOOT_COL_PINK);
        }

        if (trace_x == 0U)
        {
            target_stage = 0U;
        }
        else if (trace_x < 80U)
        {
            target_stage = 1U;
        }
        else if (trace_x < BOOT_PLOT_W)
        {
            target_stage = 2U;
        }
        else
        {
            target_stage = 3U;
        }

        if (target_stage != stage)
        {
            stage = target_stage;
            boot_draw_status(stage);
        }

        /* 满格瞬间切换绿色完成态, 并从绘制完成后开始停留 1s */
        if (trace_x >= BOOT_PLOT_W)
        {
            if (complete_shown == 0U)
            {
                boot_render_complete(title);
                complete_shown = 1U;
                complete_tick = HAL_GetTick();
            }
            else if ((HAL_GetTick() - complete_tick) >= BOOT_DONE_HOLD_MS)
            {
                break;
            }
        }

        /* 异常时序兜底, 正常情况下不会先于 1s 完成停留触发 */
        if (elapsed >= BOOT_FAILSAFE_MS)
        {
            break;
        }

        HAL_Delay(2U);
    }
}

/* ------------------------------------------------------------------ */
/*  页面纵向扫描切换                                                    */
/*                                                                     */
/*  STM32F103CB 无第二帧缓冲, 不能保存/平移整屏。这里利用 LCD 全局裁剪窗, */
/*  将目标页完整绘制 N 次, 每次只落一个水平条带; 条带前沿画主题色扫描线。 */
/*  页面 Init 会复位各自的文本缓存, 因此分条带重绘不会被“内容未变化”跳过。 */
/* ------------------------------------------------------------------ */

#define UI_WIPE_BAND_H       12U   /* 每条带高度 px, 240/12 = 20 步 */
#define UI_WIPE_OVERLAP       8U   /* 回盖行数需覆盖 2px 扫描线 + 7px 端刻度 */
#define UI_WIPE_FRAME_MS     12U   /* 单步最短耗时, 给扫描线稳定的视觉节奏 */

#define UI_DIR_FORWARD         1
#define UI_DIR_BACKWARD      (-1)

static uint8_t ui_page_index(UI_Page_t page)
{
    for (uint8_t i = 0U; i < (uint8_t)NUM_PAGES; i++)
    {
        if (page_order[i] == page)
        {
            return i;
        }
    }
    return 0U;
}

static uint16_t ui_page_accent(UI_Page_t page)
{
    switch (page)
    {
    case UI_PAGE_HEALTH:  return 0xFA6FU;  /* #FF4D7D */
    case UI_PAGE_CLOCK:   return 0xFE07U;  /* #FFC23B */
    case UI_PAGE_ESP:     return 0x4D3FU;  /* #4DA6FF */
    case UI_PAGE_SYSINFO: return 0x273FU;  /* #27E6FF */
    default:              return 0x273FU;
    }
}

static void ui_render_page(UI_Page_t page)
{
    switch (page)
    {
    case UI_PAGE_HEALTH:  DashMgr_Render(); break;
    case UI_PAGE_CLOCK:   ClockUI_Draw();   break;
    case UI_PAGE_ESP:     EspUI_Draw();     break;
    case UI_PAGE_SYSINFO: SysUI_Draw();     break;
    default: break;
    }
}

static void ui_wipe_edge_down(uint16_t width, int16_t bottom_excl, uint16_t color)
{
    int16_t y = (int16_t)(bottom_excl - 2);

    if (y < 0)
    {
        return;
    }

    /* 高光线和两端 HUD 小刻度都在当前裁剪条带内部 */
    LCD_DrawFillRect(0U, (uint16_t)y, width, 2U, color);
    if (bottom_excl >= 8)
    {
        LCD_DrawFillRect(0U, (uint16_t)(bottom_excl - 7), 3U, 7U, color);
        LCD_DrawFillRect((uint16_t)(width - 3U),
                         (uint16_t)(bottom_excl - 7), 3U, 7U, color);
    }
}

static void ui_wipe_edge_up(uint16_t width, int16_t top, uint16_t color)
{
    LCD_DrawFillRect(0U, (uint16_t)top, width, 2U, color);
    LCD_DrawFillRect(0U, (uint16_t)top, 3U, 7U, color);
    LCD_DrawFillRect((uint16_t)(width - 3U), (uint16_t)top, 3U, 7U, color);
}

static void ui_wipe_wait_frame(uint32_t frame_tick)
{
    uint32_t elapsed = HAL_GetTick() - frame_tick;

    if (elapsed < UI_WIPE_FRAME_MS)
    {
        HAL_Delay(UI_WIPE_FRAME_MS - elapsed);
    }
}

static void UiMgr_TransitionTo(UI_Page_t target, int8_t direction)
{
    const uint16_t width = LCD_GetWidth();
    const uint16_t height = LCD_GetHeight();
    const uint16_t accent = ui_page_accent(target);

    current_page = target;

    /* 慢变采样只在过渡前做一次, 不随每个条带重复执行 (避免充电确认计数被快速推进) */
    if (target == UI_PAGE_HEALTH)
    {
        DashMgr_PrepareRedraw();
    }
    else if (target == UI_PAGE_CLOCK)
    {
        RTC_LCD_PrepareRedraw();
    }

    if (direction >= 0)
    {
        int16_t edge = 0;   /* 已展开区域的下边界 (不含) */

        while (edge < (int16_t)height)
        {
            int16_t next = (int16_t)(edge + (int16_t)UI_WIPE_BAND_H);
            int16_t top;
            uint32_t frame_tick = HAL_GetTick();

            if (next > (int16_t)height)
            {
                next = (int16_t)height;
            }

            /* 回盖 2 行, 让上一步的扫描线被目标页内容覆盖 */
            top = (edge == 0) ? 0 : (int16_t)(edge - UI_WIPE_OVERLAP);

            LCD_SetClipRect(0U, (uint16_t)top, width,
                            (uint16_t)(next - top));
            ui_render_page(target);

            if (next < (int16_t)height)
            {
                ui_wipe_edge_down(width, next, accent);
            }

            edge = next;
            ui_wipe_wait_frame(frame_tick);
        }
    }
    else
    {
        int16_t top = (int16_t)height;  /* 尚未展开的顶部边界 */

        while (top > 0)
        {
            int16_t next_top = (int16_t)(top - (int16_t)UI_WIPE_BAND_H);
            int16_t bottom_excl;
            uint32_t frame_tick = HAL_GetTick();

            if (next_top < 0)
            {
                next_top = 0;
            }

            /* 回盖旧扫描线所在的 2 行; 首帧直接到屏幕底部 */
            bottom_excl = (top >= (int16_t)height)
                        ? (int16_t)height
                        : (int16_t)(top + UI_WIPE_OVERLAP);
            if (bottom_excl > (int16_t)height)
            {
                bottom_excl = (int16_t)height;
            }

            LCD_SetClipRect(0U, (uint16_t)next_top, width,
                            (uint16_t)(bottom_excl - next_top));
            ui_render_page(target);

            if (next_top > 0)
            {
                ui_wipe_edge_up(width, next_top, accent);
            }

            top = next_top;
            ui_wipe_wait_frame(frame_tick);
        }
    }

    LCD_ResetClip();
}

void UiMgr_Init(void)
{
    /* DashMgr_Init() 只采样数据不刷屏; 在这里先播放开机动画, 再统一画首屏。 */
    BootLogo_Play();

    current_page = UI_PAGE_CLOCK;

    /* 若用户按键跳过, 把当前电平作为 B/C 边沿基线, 防止首帧误切页。 */
    keyB_prev = Key_IsPressed(KEY_B);
    keyC_prev = Key_IsPressed(KEY_C);

    ClockUI_Draw();
}

void UiMgr_Process(void)
{
    uint8_t keyB_now;
    uint8_t keyC_now;

    Key_Scan();

    keyB_now = Key_IsPressed(KEY_B);
    keyC_now = Key_IsPressed(KEY_C);

    if (keyC_now && !keyC_prev)
    {
        UI_Page_t prev = page_prev(current_page);
        if (prev != current_page)
        {
            UiMgr_TransitionTo(prev, UI_DIR_BACKWARD);
        }
    }
    if (keyB_now && !keyB_prev)
    {
        UI_Page_t next = page_next(current_page);
        if (next != current_page)
        {
            UiMgr_TransitionTo(next, UI_DIR_FORWARD);
        }
    }

    keyB_prev = keyB_now;
    keyC_prev = keyC_now;

    switch (current_page)
    {
    case UI_PAGE_CLOCK:
        RTC_LCD_Update();
        break;
    case UI_PAGE_ESP:
        EspUI_Update();
        break;
    case UI_PAGE_SYSINFO:
        SysUI_Update();
        break;
    case UI_PAGE_HEALTH:
    default:
        DashMgr_Task();
        break;
    }
}

UI_Page_t UiMgr_GetPage(void)
{
    return current_page;
}

void UiMgr_SetPage(UI_Page_t page)
{
    uint8_t from_index;
    uint8_t to_index;
    uint8_t forward_steps;
    int8_t direction;

    if (page > UI_PAGE_SYSINFO) return;
    if (page == current_page) return;

    /* shell `page` 等非按键入口没有前进/后退语义; 按页序最短方向选择扫描方向 */
    from_index = ui_page_index(current_page);
    to_index = ui_page_index(page);
    forward_steps = (uint8_t)((to_index + NUM_PAGES - from_index) % NUM_PAGES);
    direction = (forward_steps <= (uint8_t)(NUM_PAGES / 2U))
              ? UI_DIR_FORWARD : UI_DIR_BACKWARD;

    UiMgr_TransitionTo(page, direction);
}
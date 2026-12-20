/**
 * @file    st7789v.c
 * @brief   ST7789V TFT 液晶屏驱动实现 (SPI1 + DMA 行缓冲)
 *
 * 显示模型:
 *   - 颜色格式 RGB565, 每像素 2 字节, 发送时高字节在前;
 *   - 通过 DC 引脚区分命令 (低) 与数据 (高);
 *   - 大区域填充 / 字符绘制使用 DMA 逐行发送: 先把一行像素填入 lcd_linebuf,
 *     再用 HAL_SPI_Transmit_DMA 发出, 在 TxCplt 中断里链式启动下一行, 直到发完.
 *
 * 并发说明:
 *   lcd_linebuf / dma_busy / dma_rows_left 在主循环 (填缓冲+启动) 与 SPI DMA
 *   完成中断 (推进行计数) 之间共享, 故标记为 volatile; 调用方始终在 LCD_DmaStart
 *   之后紧跟 LCD_DmaWait 忙等, 保证同一时刻只有一次 DMA 事务在进行.
 */
#include "st7789v.h"
#include "spi.h"
#include <stdio.h>

/* DC=0 写命令, DC=1 写数据; RST 硬件复位 */
#define LCD_CMD()    HAL_GPIO_WritePin(LCD_DC_GPIO_Port, LCD_DC_Pin, GPIO_PIN_RESET)
#define LCD_DATA()   HAL_GPIO_WritePin(LCD_DC_GPIO_Port, LCD_DC_Pin, GPIO_PIN_SET)
#define LCD_RST_H()  HAL_GPIO_WritePin(LCD_RST_GPIO_Port, LCD_RST_Pin, GPIO_PIN_SET)
#define LCD_RST_L()  HAL_GPIO_WritePin(LCD_RST_GPIO_Port, LCD_RST_Pin, GPIO_PIN_RESET)

#define LCD_SPI_TIMEOUT  5000   /**< 阻塞式 SPI 传输超时 (ms), 仅用于单字节命令/数据 */

extern SPI_HandleTypeDef hspi1;
extern const unsigned char font6x8[];   /**< 6x8 ASCII 点阵, 每字符 6 字节, 每字节一列, bit0=顶行 */

/* 当前旋转方向下的有效分辨率 */
static uint16_t lcd_width;
static uint16_t lcd_height;

/* 全局裁剪窗 (含端点), 默认等于整屏; 页面切换扫描动画按水平条带收窄它 */
static int16_t clip_x1;
static int16_t clip_y1;
static int16_t clip_x2;
static int16_t clip_y2;

/* DMA 单行像素缓冲: 横屏最大 320 像素 × RGB565 = 640 字节 */
static uint8_t  lcd_linebuf[320U * 2U];

/* DMA 事务状态: 剩余行数 / 忙标志 / 每行字节数 (ISR 与主循环共享) */
static volatile uint16_t dma_rows_left;
static volatile uint8_t  dma_busy;
static uint32_t          dma_row_bytes;

/* ========================== 底层 SPI 读写 ========================== */

/** @brief 写一个命令字节 (DC 拉低) */
static inline void LCD_WriteCmd(uint8_t cmd)
{
    LCD_CMD();
    HAL_SPI_Transmit(&hspi1, &cmd, 1, LCD_SPI_TIMEOUT);
}

/** @brief 写一个数据字节 (DC 拉高) */
static inline void LCD_WriteData8(uint8_t data)
{
    LCD_DATA();
    HAL_SPI_Transmit(&hspi1, &data, 1, LCD_SPI_TIMEOUT);
}

/** @brief 写一个 16 位数据 (高字节在前) */
static inline void LCD_WriteData16(uint16_t data)
{
    uint8_t buf[2] = { (uint8_t)(data >> 8), (uint8_t)(data & 0xFF) };
    LCD_DATA();
    HAL_SPI_Transmit(&hspi1, buf, 2, LCD_SPI_TIMEOUT);
}

/**
 * @brief  设置后续写入的显存窗口
 * @param  x1,y1  窗口左上角 (含)
 * @param  x2,y2  窗口右下角 (含)
 * @note   0x2A=列地址, 0x2B=行地址, 0x2C=开始写显存
 */
static inline void LCD_SetAddrWindow(uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2)
{
    LCD_WriteCmd(0x2A);
    LCD_WriteData16(x1);
    LCD_WriteData16(x2);
    LCD_WriteCmd(0x2B);
    LCD_WriteData16(y1);
    LCD_WriteData16(y2);
    LCD_WriteCmd(0x2C);
}

/** @brief 把全局裁剪窗恢复为当前旋转方向下的整屏 */
static void LCD_ClipResetInternal(void)
{
    clip_x1 = 0;
    clip_y1 = 0;
    clip_x2 = (int16_t)lcd_width - 1;
    clip_y2 = (int16_t)lcd_height - 1;
}

/* ========================== DMA 行发送 ========================== */

/**
 * @brief  启动一次多行 DMA 发送 (第一行数据已在 lcd_linebuf 中)
 * @param  rows       要发送的总行数
 * @param  row_bytes  每行的字节数 (= 像素宽 * 2)
 * @note   会先等上一次 DMA 事务结束, 再启动新事务; 后续行在 TxCplt 中断中链式启动
 */
static void LCD_DmaStart(uint16_t rows, uint32_t row_bytes)
{
    while (dma_busy);
    dma_rows_left = rows;
    dma_row_bytes = row_bytes;
    dma_busy = 1;
    HAL_SPI_Transmit_DMA(&hspi1, lcd_linebuf, row_bytes);
}

/** @brief 忙等当前 DMA 事务全部完成 */
static void LCD_DmaWait(void)
{
    while (dma_busy);
}

/**
 * @brief  SPI 发送完成中断回调 (HAL 弱符号覆盖, 全工程仅此一份)
 * @note   每发完一行, 若还有剩余行则用同一 lcd_linebuf 继续发 (填充/字符场景下
 *         各行内容相同或已在主循环预先填好), 否则清零 dma_busy 通知主循环
 */
void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *hspi)
{
    if (hspi->Instance != SPI1) return;
    dma_rows_left--;
    if (dma_rows_left > 0)
        HAL_SPI_Transmit_DMA(&hspi1, lcd_linebuf, dma_row_bytes);
    else
        dma_busy = 0;
}

/**
 * @brief  用 DMA 填充一个矩形区域为纯色
 * @param  x,y  左上角; w,h  宽高; color  RGB565
 * @note   把一行的像素在 lcd_linebuf 中铺好, 然后连续发送 h 行 (每行内容相同)
 */
static void LCD_FillArea_DMA(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color)
{
    int32_t x2 = (int32_t)x + (int32_t)w - 1;
    int32_t y2 = (int32_t)y + (int32_t)h - 1;

    if (w == 0 || h == 0) return;

    /* 与全局裁剪窗求交; 页面扫描切换时只有当前水平条带真正落屏 */
    if ((int32_t)x < clip_x1) x = (uint16_t)clip_x1;
    if ((int32_t)y < clip_y1) y = (uint16_t)clip_y1;
    if (x2 > clip_x2) x2 = clip_x2;
    if (y2 > clip_y2) y2 = clip_y2;

    if ((int32_t)x > x2 || (int32_t)y > y2) return;

    w = (uint16_t)(x2 - (int32_t)x + 1);
    h = (uint16_t)(y2 - (int32_t)y + 1);

    uint32_t row_bytes = (uint32_t)w * 2;
    if (row_bytes > sizeof(lcd_linebuf)) return;   /* 防御: 超出单行缓冲则不画 */

    LCD_SetAddrWindow(x, y, x + w - 1, y + h - 1);

    uint8_t hi = (uint8_t)(color >> 8);
    uint8_t lo = (uint8_t)(color & 0xFF);

    for (uint16_t i = 0; i < w; i++)
    {
        lcd_linebuf[i * 2]     = hi;
        lcd_linebuf[i * 2 + 1] = lo;
    }

    LCD_DATA();
    LCD_DmaStart(h, row_bytes);
    LCD_DmaWait();
}

/* ========================== 旋转 / 初始化 ========================== */

/**
 * @brief  设置屏幕旋转方向
 * @param  rot  0~3, 对应 LCD_ROT_0/90/180/270
 * @note   通过 MADCTL (0x36) 的 MY/MX/MV 位组合实现, 同时更新逻辑分辨率
 *         0x00=0°, 0x60=90°(MX+MV), 0xC0=180°(MY+MX), 0xA0=270°(MY+MV)
 */
void LCD_SetRotation(uint8_t rot)
{
    uint8_t madctl;
    switch (rot & 3)
    {
    case 0:  madctl = 0x00; lcd_width = ST7789V_WIDTH;  lcd_height = ST7789V_HEIGHT; break;
    case 1:  madctl = 0x60; lcd_width = ST7789V_HEIGHT; lcd_height = ST7789V_WIDTH;  break;
    case 2:  madctl = 0xC0; lcd_width = ST7789V_WIDTH;  lcd_height = ST7789V_HEIGHT; break;
    default: madctl = 0xA0; lcd_width = ST7789V_HEIGHT; lcd_height = ST7789V_WIDTH;  break;
    }
    LCD_ClipResetInternal();
    LCD_WriteCmd(0x36);
    LCD_WriteData8(madctl);
}

/**
 * @brief  复位并初始化 ST7789V 控制器
 * @note   序列: 硬件复位 -> 退出睡眠 (0x11) -> MADCTL 默认 0° -> 像素格式 RGB565
 *         (0x3A=0x55) -> 开显示 (0x29); 旋转默认 0°
 */
void LCD_Init(void)
{
    lcd_width  = ST7789V_WIDTH;
    lcd_height = ST7789V_HEIGHT;
    LCD_ClipResetInternal();

    HAL_Delay(10);
    LCD_RST_H();
    HAL_Delay(10);
    LCD_RST_L();
    HAL_Delay(150);
    LCD_RST_H();
    HAL_Delay(150);

    LCD_WriteCmd(0x11);          /* SLPOUT: 退出睡眠模式 */
    HAL_Delay(150);

    LCD_WriteCmd(0x36);          /* MADCTL: 内存访问控制, 默认 0° */
    LCD_WriteData8(0x00);

    LCD_WriteCmd(0x3A);          /* COLMOD: 接口像素格式 0x55 = 16bit RGB565 */
    LCD_WriteData8(0x55);

    LCD_WriteCmd(0x29);          /* DISPON: 开显示 */
    HAL_Delay(10);
}

/* ========================== 基础绘图 ========================== */

/** @brief 全屏填充指定颜色 */
void LCD_Clear(uint16_t color)
{
    LCD_FillArea_DMA(0, 0, lcd_width, lcd_height, color);
}

/** @brief 画单个像素 (越界则忽略) */
void LCD_DrawPixel(uint16_t x, uint16_t y, uint16_t color)
{
    if (x >= lcd_width || y >= lcd_height) return;
    if ((int32_t)x < clip_x1 || (int32_t)x > clip_x2 ||
        (int32_t)y < clip_y1 || (int32_t)y > clip_y2) return;
    LCD_SetAddrWindow(x, y, x, y);
    LCD_WriteData16(color);
}

/**
 * @brief 设置全局矩形裁剪窗 (坐标含端点, 自动钳制到屏幕范围)
 * @note  主要给页面切换扫描动画使用; 设置后所有填充/线段/字符都会与该区域求交。
 */
void LCD_SetClipRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    int32_t x2;
    int32_t y2;

    if (w == 0U || h == 0U)
    {
        clip_x1 = 1;
        clip_x2 = 0;   /* 空区间: clip_x1 > clip_x2, 所有绘制被裁掉 */
        clip_y1 = 1;
        clip_y2 = 0;
        return;
    }

    x2 = (int32_t)x + (int32_t)w - 1;
    y2 = (int32_t)y + (int32_t)h - 1;

    clip_x1 = (x > lcd_width) ? (int16_t)lcd_width : (int16_t)x;
    clip_y1 = (y > lcd_height) ? (int16_t)lcd_height : (int16_t)y;
    clip_x2 = (x2 >= (int32_t)lcd_width) ? (int16_t)(lcd_width - 1U) : (int16_t)x2;
    clip_y2 = (y2 >= (int32_t)lcd_height) ? (int16_t)(lcd_height - 1U) : (int16_t)y2;

    if (clip_x1 > clip_x2 || clip_y1 > clip_y2)
    {
        clip_x1 = 1;
        clip_x2 = 0;
        clip_y1 = 1;
        clip_y2 = 0;
    }
}

/** @brief 清除全局裁剪, 恢复整屏绘制 */
void LCD_ResetClip(void)
{
    LCD_ClipResetInternal();
}

/** @brief 画实心矩形 (自动裁剪到屏幕范围内) */
void LCD_DrawFillRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color)
{
    if (x + w > lcd_width)  w = lcd_width - x;
    if (y + h > lcd_height) h = lcd_height - y;
    if (w == 0 || h == 0) return;
    LCD_FillArea_DMA(x, y, w, h, color);
}

/** @brief 画水平线 (len 个像素) */
void LCD_DrawHLine(uint16_t x, uint16_t y, uint16_t len, uint16_t color)
{
    LCD_DrawFillRect(x, y, len, 1, color);
}

/** @brief 画垂直线 (len 个像素) */
void LCD_DrawVLine(uint16_t x, uint16_t y, uint16_t len, uint16_t color)
{
    LCD_DrawFillRect(x, y, 1, len, color);
}

/** @brief 画空心矩形边框 (四条边) */
void LCD_DrawRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color)
{
    LCD_DrawFillRect(x, y, w, 1, color);
    LCD_DrawFillRect(x, y + h - 1, w, 1, color);
    LCD_DrawFillRect(x, y, 1, h, color);
    LCD_DrawFillRect(x + w - 1, y, 1, h, color);
}

/* ========================== 文字输出 ========================== */

/**
 * @brief  写一个字符 (uint16_t 坐标版本, 转调 WriteCharExt)
 * @param  x,y  字符左上角; ch  字符 (仅 32~126 可打印, 其余显示 '?')
 * @param  fg   前景色; bg  背景色; size  放大倍数 (每个点阵像素放大为 size×size)
 */
void LCD_WriteChar(uint16_t x, uint16_t y, char ch, uint16_t fg, uint16_t bg, uint8_t size)
{
    LCD_WriteCharExt((int16_t)x, (int16_t)y, ch, fg, bg, size);
}

/**
 * @brief  写一个字符 (带符号坐标, 自动按屏幕边界裁剪)
 * @note   等价于以全屏 [0,0,width,height] 为裁剪框调用 WriteCharClip
 */
void LCD_WriteCharExt(int16_t x, int16_t y, char ch, uint16_t fg, uint16_t bg, uint8_t size)
{
    LCD_WriteCharClip(x, y, ch, fg, bg, size,
                      0, 0, (int16_t)lcd_width, (int16_t)lcd_height);
}

/**
 * @brief  写一个字符, 并裁剪到指定矩形区域内 (可用于局部区域滚动/覆盖)
 * @param  ch_x,ch_y  字符左上角; size  放大倍数
 * @param  clip_x,clip_y,clip_w,clip_h  裁剪矩形 (字符超出该矩形的部分不绘制)
 *
 * 算法要点:
 *   - font6x8 每字符 6 列 x 8 行, 每字节存一列 8 个像素 (bit0 为顶行);
 *   - 放大 size 倍时, 用 col/size 取最近邻列, 同一行重复写 size 个像素行实现纵向放大;
 *   - 先求字符框与裁剪框的交集 [eff_x1,eff_x2) x [eff_y1,eff_y2), 空集则直接返回;
 *   - 逐点阵行 (0~7) 计算其屏上位置 py, 裁剪到 [eff_y1,eff_y2) 内, 把该行像素填入
 *     lcd_linebuf, 再用 DMA 连续发送 row_h 行 (纵向放大的重复行).
 */
void LCD_WriteCharClip(int16_t ch_x, int16_t ch_y, char ch, uint16_t fg, uint16_t bg, uint8_t size,
                       int16_t clip_x, int16_t clip_y, int16_t clip_w, int16_t clip_h)
{
    if (ch < 32 || ch > 126) ch = '?';
    const unsigned char *glyph = &font6x8[(ch - 32) * 6];

    int16_t cw  = (int16_t)(6 * size);   /* 字符逻辑宽 (像素) */
    int16_t ch_ = (int16_t)(8 * size);   /* 字符逻辑高 (像素) */

    /* 字符框与裁剪框取交集, 并钳制到屏幕范围内 */
    int16_t eff_x1 = (ch_x > clip_x) ? ch_x : clip_x;
    int16_t eff_y1 = (ch_y > clip_y) ? ch_y : clip_y;
    int16_t eff_x2 = (ch_x + cw  < clip_x + clip_w)  ? (ch_x + cw)  : (clip_x + clip_w);
    int16_t eff_y2 = (ch_y + ch_ < clip_y + clip_h)  ? (ch_y + ch_)  : (clip_y + clip_h);

    if (eff_x1 < 0)              eff_x1 = 0;
    if (eff_y1 < 0)              eff_y1 = 0;
    if (eff_x2 > (int16_t)lcd_width)  eff_x2 = (int16_t)lcd_width;
    if (eff_y2 > (int16_t)lcd_height) eff_y2 = (int16_t)lcd_height;

    /* 再与全局扫描裁剪窗求交 */
    if (eff_x1 < clip_x1) eff_x1 = clip_x1;
    if (eff_y1 < clip_y1) eff_y1 = clip_y1;
    if (eff_x2 > (int16_t)(clip_x2 + 1)) eff_x2 = (int16_t)(clip_x2 + 1);
    if (eff_y2 > (int16_t)(clip_y2 + 1)) eff_y2 = (int16_t)(clip_y2 + 1);

    if (eff_x2 <= eff_x1 || eff_y2 <= eff_y1) return;   /* 无交集, 不画 */

    int16_t col_off = eff_x1 - ch_x;   /* 横向裁剪起始列偏移 (像素) */
    int16_t w = eff_x2 - eff_x1;       /* 实际绘制宽度 (像素) */

    uint8_t hi_fg = (uint8_t)(fg >> 8), lo_fg = (uint8_t)(fg & 0xFF);
    uint8_t hi_bg = (uint8_t)(bg >> 8), lo_bg = (uint8_t)(bg & 0xFF);

    uint32_t row_bytes = (uint32_t)w * 2;
    if (row_bytes > sizeof(lcd_linebuf)) return;   /* 超出行缓冲则放弃 */

    /* 逐点阵行渲染 */
    for (uint8_t row = 0; row < 8; row++)
    {
        int16_t py = ch_y + (int16_t)row * (int16_t)size;   /* 该行在屏上的顶 y */
        int16_t row_h = (int16_t)size;                      /* 该行高度 (纵向放大) */

        /* 把该行裁剪到 [eff_y1, eff_y2) 内 */
        if (py + row_h <= eff_y1) continue;   /* 整行在裁剪框上方, 跳过 */
        if (py >= eff_y2) break;              /* 已到裁剪框下方, 后续行无需处理 */
        if (py < eff_y1)   { row_h += py - eff_y1; py = eff_y1; }   /* 裁顶部 */
        if (py + row_h > eff_y2) row_h = eff_y2 - py;               /* 裁底部 */
        if (row_h <= 0) continue;

        /* 按列填充行缓冲: 前景/背景由字形位决定, 最近邻放大 */
        int16_t pix_in_row = 0;
        for (int16_t col = col_off; col < cw && pix_in_row < w; col++)
        {
            uint8_t bit = (glyph[col / size] >> row) & 0x01;
            uint8_t hi = bit ? hi_fg : hi_bg;
            uint8_t lo = bit ? lo_fg : lo_bg;
            lcd_linebuf[pix_in_row * 2]     = hi;
            lcd_linebuf[pix_in_row * 2 + 1] = lo;
            pix_in_row++;
        }
        /* 右侧不足部分补背景色 (字符宽度小于裁剪窗口时) */
        for (; pix_in_row < w; pix_in_row++)
        {
            lcd_linebuf[pix_in_row * 2]     = hi_bg;
            lcd_linebuf[pix_in_row * 2 + 1] = lo_bg;
        }

        LCD_SetAddrWindow((uint16_t)eff_x1, (uint16_t)py,
                          (uint16_t)(eff_x1 + w - 1), (uint16_t)(py + row_h - 1));
        LCD_DATA();
        LCD_DmaStart((uint16_t)row_h, row_bytes);
        LCD_DmaWait();
    }
}

/** @brief 写字符串 (从左到右, 每字符宽 6*size, 不自动换行) */
void LCD_WriteString(uint16_t x, uint16_t y, const char *str, uint16_t fg, uint16_t bg, uint8_t size)
{
    while (*str)
    {
        LCD_WriteChar(x, y, *str, fg, bg, size);
        x += 6 * size;
        str++;
    }
}

/** @brief 写一个 32 位有符号整数 (内部转字符串再输出) */
void LCD_WriteNum(uint16_t x, uint16_t y, int32_t num, uint16_t fg, uint16_t bg, uint8_t size)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%ld", num);
    LCD_WriteString(x, y, buf, fg, bg, size);
}

uint16_t LCD_GetWidth(void)  { return lcd_width; }
uint16_t LCD_GetHeight(void) { return lcd_height; }
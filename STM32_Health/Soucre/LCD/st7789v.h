/**
 * @file    st7789v.h
 * @brief   ST7789V TFT 液晶屏驱动接口 (240x320, SPI 接口, RGB565)
 *
 * 驱动特性:
 *   - 硬件 SPI1 + DMA 行缓冲发送, 刷屏速度快;
 *   - 支持 0/90/180/270 度旋转;
 *   - 提供基础绘图 (点/线/矩形) 与 6x8 点阵字符/字符串/数字输出;
 *   - 字符绘制支持屏边界裁剪 (WriteCharExt) 和任意矩形裁剪 (WriteCharClip).
 */
#ifndef __ST7789V_H
#define __ST7789V_H

#include "main.h"
#include "spi.h"
#include <stdint.h>

/* 物理分辨率 (旋转 0 度时的宽高) */
#define ST7789V_WIDTH     240
#define ST7789V_HEIGHT    320

/* 常用颜色 (RGB565, 高字节在前发送) */
#define ST7789V_BLACK     0x0000
#define ST7789V_WHITE     0xFFFF
#define ST7789V_RED       0xF800
#define ST7789V_GREEN     0x07E0
#define ST7789V_BLUE      0x001F
#define ST7789V_YELLOW    0xFFE0
#define ST7789V_CYAN      0x07FF
#define ST7789V_MAGENTA   0xF81F
#define ST7789V_GRAY      0x8410

/** 屏幕旋转方向 */
typedef enum {
    LCD_ROT_0   = 0,   /**< 竖屏, 正常方向 240x320 */
    LCD_ROT_90  = 1,   /**< 横屏 320x240 */
    LCD_ROT_180 = 2,   /**< 倒置竖屏 240x320 */
    LCD_ROT_270 = 3,   /**< 倒置横屏 320x240 */
} LCD_Rotation_t;

/* 初始化与全局控制 */
void LCD_Init(void);                  /**< 复位并初始化控制器, 默认旋转 0 度 */
void LCD_SetRotation(uint8_t rot);    /**< 设置旋转方向 (rot & 3), 同步更新 lcd_width/height */
uint16_t LCD_GetWidth(void);          /**< 当前旋转方向下的有效宽度 */
uint16_t LCD_GetHeight(void);         /**< 当前旋转方向下的有效高度 */

/* 基础绘图 */
void LCD_Clear(uint16_t color);                                   /**< 全屏填充 */
void LCD_DrawPixel(uint16_t x, uint16_t y, uint16_t color);       /**< 画点 (带边界检查) */
void LCD_DrawHLine(uint16_t x, uint16_t y, uint16_t len, uint16_t color);  /**< 水平线 */
void LCD_DrawVLine(uint16_t x, uint16_t y, uint16_t len, uint16_t color);  /**< 垂直线 */
void LCD_DrawRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);      /**< 空心矩形边框 */
void LCD_DrawFillRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);  /**< 实心矩形 (带边界裁剪) */

/* 全局裁剪窗: 设置后所有图元/文字仅落在矩形内; 传 w=0/h=0 可暂时禁止绘制 */
void LCD_SetClipRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h);
void LCD_ResetClip(void);   /**< 恢复为整屏裁剪 */

/* 文字输出 (字体 6x8, 支持 size 倍整数放大) */
void LCD_WriteChar(uint16_t x, uint16_t y, char ch, uint16_t fg, uint16_t bg, uint8_t size);
void LCD_WriteCharExt(int16_t x, int16_t y, char ch, uint16_t fg, uint16_t bg, uint8_t size);
void LCD_WriteCharClip(int16_t ch_x, int16_t ch_y, char ch, uint16_t fg, uint16_t bg, uint8_t size,
                       int16_t clip_x, int16_t clip_y, int16_t clip_w, int16_t clip_h);
void LCD_WriteString(uint16_t x, uint16_t y, const char *str, uint16_t fg, uint16_t bg, uint8_t size);
void LCD_WriteNum(uint16_t x, uint16_t y, int32_t num, uint16_t fg, uint16_t bg, uint8_t size);

#endif /* __ST7789V_H */
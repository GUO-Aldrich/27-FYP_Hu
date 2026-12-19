/**
 * @file    rtc_ui.h
 * @brief   RTC 上层 UI: 串口打印时间 / 设置时间 / LCD 翻页时钟显示
 *
 * 依赖: rtc_bare (底层计数器读写) + st7789v (LCD) + alarm (电池电压)
 */
#ifndef __RTC_UI_H
#define __RTC_UI_H

#include "main.h"
#include <stdint.h>

/* ---------------- 串口 / 设置接口 ---------------- */

/** 打印当前日期、时间、星期及电池电压到串口 (格式: [RTC] YYYY-MM-DD Wkd HH:MM:SS  BAT: x.xxV) */
void RTC_PrintTime(void);

/**
 * @brief  设置 RTC 日期与时间, 并写入"已配置"魔数 (掉电由 VBAT 保持)
 * @param  year     年份偏移 (0~99, 即 2000+year)
 * @param  month    月 (1~12)
 * @param  day      日 (1~31)
 * @param  hours    时 (0~23)
 * @param  minutes  分 (0~59)
 * @param  seconds  秒 (0~59)
 */
void RTC_SetTime(uint8_t year, uint8_t month, uint8_t day,
                 uint8_t hours, uint8_t minutes, uint8_t seconds);

/* ---------------- LCD 翻页时钟接口 ---------------- */

/** 初始化 LCD 时钟界面: 清屏、居中绘制初始时间、绘制电量 */
void RTC_LCD_Init(void);

/** 周期刷新: 比较时间字符串变化位, 对变化的数字做翻页动画, 并刷新电量 */
void RTC_LCD_Update(void);

#endif /* __RTC_UI_H */
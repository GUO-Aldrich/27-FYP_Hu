/**
 * @file    rtc_ui.h
 * @brief   RTC 时钟页: 串口时间打印 / 时间设置 / LCD 数字仪表轨时钟
 *
 * LCD 布局 (320x240 横屏):
 *   - 顶栏: RTC/CLOCK、WiFi、电池、2/4;
 *   - 左侧主卡: HH:MM 与两位秒数 (共用翻页动画)、日期/星期、
 *     年内日/ISO 周、秒进度条;
 *   - 右侧 TODAY 卡: 当天进度百分比/进度条、周数、年内日、周末标记;
 *   - 底部天气横幅: ESP8266 直连获取的室外温度/天气码/湿度/风速,
 *     以及 AHT20 室内温湿度; 电池百分比保留在顶栏;
 *   - 底栏: A/B/C 按键提示和 4 页指示, 当前为第 2 页。
 *
 * 依赖: rtc_bare + st7789v + dashboard 状态组件 + ESP8266 天气缓存 + AHT20。
 */
#ifndef __RTC_UI_H
#define __RTC_UI_H

#include "main.h"
#include <stdint.h>

/* ---------------- 串口 / 设置接口 ---------------- */

/** 打印当前日期、时间、星期及电池电压到串口 */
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

/* 网络/客户端校时结果码 */
#define RTC_SET_TIME_OK          0U
#define RTC_SET_TIME_BAD_VALUE   1U
#define RTC_SET_TIME_OUT_OF_RANGE 2U

/**
 * @brief  用 Unix UTC 秒 + 时区偏移设置 RTC
 * @param  unix_utc       1970-01-01 起的 UTC 秒数
 * @param  offset_seconds 目标时区相对 UTC 的东向偏移秒数（北京为 +28800）
 * @retval RTC_SET_TIME_* 结果码
 */
uint8_t RTC_SetUnixTimeWithOffset(uint32_t unix_utc, int32_t offset_seconds);

/**
 * @brief  用 UTC 年月日时分秒 + 时区偏移设置 RTC（供 SNTP asctime 解析结果使用）
 */
uint8_t RTC_SetUtcCalendarWithOffset(uint16_t year, uint8_t month, uint8_t day,
                                     uint8_t hour, uint8_t minute, uint8_t second,
                                     int32_t offset_seconds);

/* ---------------- LCD 时钟接口 ---------------- */

/** 页面临近切换前采样一次电量/充电状态 (配合扫描过渡, 不刷屏) */
void RTC_LCD_PrepareRedraw(void);

/** 初始化并完整绘制时钟仪表页 */
void RTC_LCD_Init(void);

/** 周期刷新: HH:MM 与秒位翻页动画、进度、日期、环境与状态变化检测 */
void RTC_LCD_Update(void);

#endif /* __RTC_UI_H */

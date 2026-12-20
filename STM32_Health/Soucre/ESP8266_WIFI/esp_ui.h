/**
 * @file    esp_ui.h
 * @brief   ESP8266 WiFi / TCP 链路信息 LCD 页面
 *
 * 界面布局 (320x240 横屏, 蓝紫网络链路控制台):
 *   +--------------------------------------------------------------+
 *   | ▂▄▆█ WIFI/LINK                         ● ONLINE       3/4 | 18px
 *   | ┌ WIFI STATE ───────┬ IPV4 ADDRESS ─────────────────────┐ |
 *   | │ ONLINE            │ 192.168.1.23                      │ | 58px
 *   | │ 2.4GHZ STA        │ SSID FYP-HOTSPOT                  │ |
 *   | └───────────────────┴───────────────────────────────────┘ |
 *   | ┌ LINK PIPELINE                  USART2 115200 ──────────┐ |
 *   | │ [01 WIFI] -> [02 SERVER] -> [03 APP]                  │ |
 *   | │ TCP PORT   CHANNEL     RSSI DBM            ▂▄▆█       │ | 132px
 *   | │ 8080       06          -58                 GOOD       │ |
 *   | │ [ENDPOINT 192.168.1.23:8080                READY]     │ |
 *   | └──────────────────────────────────────────────────────┘ |
 *   | A DASH  B CLK  C WIFI                            ▬ ▬ ▬ ▬  |
 *   +--------------------------------------------------------------+
 *
 * 与 SYS/INFO 页共享深空底、HUD 角标和底部按键条, 差异化在于链路流水线、
 * 端点地址条和 SSID/RSSI 信号组件。
 *
 * 设计模式:
 *   - EspUI_Init() 清屏 + 绘制静态框架 + 首帧数值;
 *   - EspUI_Update() 在主循环中周期刷新, 变化检测后才局部重绘, 无残影;
 *   - UI 只读 esp8266.c 缓存, 不直接发送 AT 指令。
 */
#ifndef __ESP_UI_H
#define __ESP_UI_H

#include "main.h"
#include <stdint.h>

/** @brief 初始化 ESP 信息页: 清屏、绘制静态框架、首帧数值 */
void EspUI_Init(void);

/** @brief 周期刷新: 检测各字段变化, 仅对变化项重绘 (非阻塞) */
void EspUI_Update(void);

#endif /* __ESP_UI_H */

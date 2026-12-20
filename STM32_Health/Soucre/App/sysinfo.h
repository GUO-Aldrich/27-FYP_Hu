/**
 * @file    sysinfo.h
 * @brief   系统信息 LCD 页面 —— 芯片 UID / Flash / SRAM / 主频 / 运行时间 / 引脚表
 *
 * 界面布局 (320x240 横屏, 深空蓝底 + HUD 角标 + 分组色):
 *   +----------------------------------------+
 *   | // SYS/INFO              ● RUN  4/4   | y=0~18
 *   +----------------------------------------+
 *   | CHIP INFO       | I/O MAP 21 PINS ...  |
 *   | STM32 F103CB    | PA1 LCD_DC | PA2 ... |
 *   | FLASH/SRAM      | ...                  |
 *   | CLK/ID          | ...                  |
 *   | UID W2/W1/W0    | ...                  |
 *   |                 | ...                  |
 *   +-----------------+----------------------+
 *   | RUNTIME         |                      |
 *   | HH:MM:SS        |  (右侧 IO 表面板)     |
 *   | TICK MS / SEC   |                      |
 *   +----------------------------------------+
 *   | A:DASH  B:CLK  C:WIFI        [][][][▬] | y=220~234
 *   +----------------------------------------+
 *
 * 左侧卡片: CHIP (5,22,126x112), RUNTIME (5,138,126x78)
 * 右侧面板: I/O MAP (135,22,180x194), 双列 11 行
 * 运行时间每秒局部刷新, 不重绘静态框架。
 */
#ifndef __SYSINFO_H
#define __SYSINFO_H

#include "main.h"
#include <stdint.h>

/** @brief 初始化系统信息页: 清屏 + 绘制静态框架 + 首帧数值 */
void SysUI_Init(void);

/** @brief 周期刷新: 只更新 Uptime (每 1s 变化一次) */
void SysUI_Update(void);

/**
 * @brief 将完整系统信息打印到串口 (shell `info` 命令调用)
 */
void SysUI_PrintSerial(void);

#endif /* __SYSINFO_H */
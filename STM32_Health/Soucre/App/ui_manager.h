/**
 * @file    ui_manager.h
 * @brief   UI 页面管理器 —— 页面枚举 / 按键扫描 / 页面调度与扫描切换
 *
 * 职责:
 *   1. 维护四页 UI_Page_t 状态机;
 *   2. 扫描 KEY_A/KEY_B/KEY_C, 在按下沿通过纵向 HUD 扫描动画切换页面;
 *   3. 主循环里按当前页面分派调用 DashMgr_Task / RTC_LCD_Update / EspUI_Update.
 *
 * 与 main.c 的解耦: main() 里只需调用 UiMgr_Init() + UiMgr_Process(),
 * 不再直接包含 UI 模块头文件或持有页面枚举变量。
 */
#ifndef __UI_MANAGER_H
#define __UI_MANAGER_H

#include "main.h"
#include <stdint.h>

typedef enum {
    UI_PAGE_HEALTH = 0,     /* 健康仪表盘: 心率/血氧/体温/波形/环境 */
    UI_PAGE_CLOCK  = 1,     /* RTC 翻页时钟 */
    UI_PAGE_ESP    = 2,     /* ESP8266 WiFi 信息 */
    UI_PAGE_SYSINFO= 3      /* 芯片 UID / Flash / 主频 / uptime / 引脚表 */
} UI_Page_t;

/** @brief 初始化 UI 管理器: 首屏绘制 + 按键 prev 状态清零 */
void UiMgr_Init(void);

/**
 * @brief 主循环周期调用: 扫描按键, 必要时切换页面, 然后分派当前页的刷新任务。
 *        内部自己 Key_Scan(), 调用方无需重复扫描。
 */
void UiMgr_Process(void);

/** @brief 查询当前页面 (其他模块可能需要根据页面做条件行为) */
UI_Page_t UiMgr_GetPage(void);

/**
 * @brief 外部请求切换页面 (shell `page` 命令等调用)
 * @param page  目标页面; 非法值被忽略
 */
void UiMgr_SetPage(UI_Page_t page);

#endif /* __UI_MANAGER_H */
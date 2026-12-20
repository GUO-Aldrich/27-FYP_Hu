/**
 * @file    dash_manager.h
 * @brief   仪表盘数据管理与刷新调度
 *
 * 职责划分:
 *   - dash_manager 负责"采 + 排期": 环境温湿度 (AHT20)、人体体温 (NTC)、电量 (ADC)、
 *     RTC 时间, 以及 PPG 样本缓存与体温记录; 按各自周期驱动 dashboard 绘制.
 *   - MAX30102 的采样主循环在 main.c 里 (非阻塞, 4s 一窗), 采样点通过
 *     DashMgr_FeedPpg() 推入, 计算结果通过 DashMgr_SetVitals() 推入.
 */
#ifndef __DASH_MANAGER_H
#define __DASH_MANAGER_H

#include "main.h"
#include "dashboard.h"
#include <stdint.h>
#include <stdbool.h>

/** @brief 初始化界面 (清屏 + 画静态框架 + 首帧数值), 需在 LCD_Init 之后调用 */
void DashMgr_Init(void);

/**
 * @brief 切回仪表页前补采一次电量/WiFi 等慢变状态 (不刷屏)
 * @note  与 DashMgr_Render() 配对, 页面扫描过渡只在开始前采样一次, 避免逐条带重复 ADC
 */
void DashMgr_PrepareRedraw(void);

/**
 * @brief 仅按当前缓存数据重绘仪表页 (可在 LCD 全局裁剪窗内重复调用)
 * @note  会复位 Dashboard 控件缓存并完整执行页面绘制逻辑; 不做 ADC/传感器采样。
 */
void DashMgr_Render(void);

/**
 * @brief 按当前数据整页重绘仪表盘 (采样 + 渲染)
 * @note  从其它页面 (如 RTC 时钟页) 切回参数页时调用, 一次画完静态框架与全部数值
 */
void DashMgr_Redraw(void);

/** @brief 周期任务, 主循环每轮调用一次 (内部按 HAL_GetTick 分频, 不会阻塞) */
void DashMgr_Task(void);

/** @brief 推入一个 PPG 红外采样点 (由 MAX30102 采样循环调用) */
void DashMgr_FeedPpg(uint32_t ir);

/** @brief 更新心率 / 血氧结果 (由 MAX30102 计算完成后调用) */
void DashMgr_SetVitals(float bpm, float spo2, bool valid);

/**
 * @brief  更新"手指是否接触心率血氧传感器"状态
 * @note   未接触时不显示体温; 接触后要等 NTC 回温并稳定若干秒才显示,
 *         由 main 用 MAX30102_IsContact() 的返回值周期性推送
 */
void DashMgr_SetContact(bool present);

/** @brief 获取界面当前持有的传感器数据 */
Dash_SensorData_t *DashMgr_GetData(void);

#endif /* __DASH_MANAGER_H */
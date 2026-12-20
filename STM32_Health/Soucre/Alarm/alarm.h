/**
 * @file    alarm.h
 * @brief   报警输出 + ADC 采样 + NTC 温度 + 电池电压 共用模块
 *
 * 职责划分 (历史原因合并在一个文件, 逻辑分四块):
 *   ┌─────────────────┐  蜂鸣器 & LED (红/黄) —— 报警输出, 低电平有效 (硬件共阳接法)
 *   ├─────────────────┤  ADC 通道轮询 —— 读 NTC (PA6) 和电池分压 (PA4), 2 个通道缓存
 *   ├─────────────────┤  NTC 热敏电阻 —— B 值公式计算人体体温
 *   └─────────────────┘  锂电池电压 —— 分压换算 + 电压阈值/滞回判定充电状态
 *
 * 硬件要点:
 *   - NTC 与 10.7kΩ 固定电阻串联分压, ADC 中点电压; 3950 B 值, 25°C R0=10kΩ
 *   - 电池 2:1 分压后进 ADC (防止 4.2V 超过 VREF 3.4V)
 *   - 无 CHRG/STD 硬件引脚, 充电状态只能靠端电压启发式判断
 */
#ifndef __ALARM_H
#define __ALARM_H

#include "main.h"
#include <stdint.h>
#include <stdbool.h>

/* ======================== 报警输出 ======================== */

/* LED / BEEP 电平极性: 硬件共阳接法, 低电平有效 (ON=低, OFF=高) */

/** @brief 蜂鸣器开 (BEEP 引脚 SET=响) */
void BEEP_On(void);
/** @brief 蜂鸣器关 */
void BEEP_Off(void);
/** @brief 蜂鸣器翻转 (用于按键反馈等) */
void BEEP_Toggle(void);

/** @brief 红色 LED 开 (低电平有效) */
void LED_Red_On(void);
/** @brief 红色 LED 关 */
void LED_Red_Off(void);
/** @brief 红色 LED 翻转 */
void LED_Red_Toggle(void);

/** @brief 黄色 LED 开 (低电平有效) */
void LED_Yellow_On(void);
/** @brief 黄色 LED 关 */
void LED_Yellow_Off(void);
/** @brief 黄色 LED 翻转 */
void LED_Yellow_Toggle(void);

/**
 * @brief 一次性设定全部报警输出
 * @param red     1=开红灯, 0=关
 * @param yellow  1=开黄灯, 0=关
 * @param beep    1=开蜂鸣, 0=关
 */
void Alarm_Set(uint8_t red, uint8_t yellow, uint8_t beep);

/** @brief 全部报警输出关闭 */
void Alarm_Stop(void);

/* ======================== ADC 采样 ======================== */

/**
 * @brief 轮询扫描 NTC 和电池分压两个 ADC 通道, 更新内部缓存
 * @note  主循环周期调用 (DashMgr_Task 里 2s 一次, RTC 页也会调用)
 *        内部顺带完成电池充电状态的迟滞判定, 调用后 Battery_IsCharging() 才是最新值
 */
void ADC_Scan(void);

/** @brief NTC 通道 (PA6) 最近一次原始 ADC 值 [0..4095] */
uint16_t ADC_GetTempRaw(void);
/** @brief 电池分压通道 (PA4) 最近一次原始 ADC 值 [0..4095] */
uint16_t ADC_GetBatRaw(void);

/** @brief NTC 中点电压 (V), 由原始 ADC * LSB 换算 */
float ADC_GetTempVoltage(void);
/** @brief 电池分压电压 (V), 原始 ADC * LSB; 真实电池电压需再乘 2 */
float ADC_GetBatVoltage(void);

/* ======================== 锂电池 ======================== */

/**
 * @brief 换算真实电池端电压 (V), 已乘分压电阻比
 * @note  ADC_Scan() 之后调用才是最新值; 典型范围 3.2~4.2V
 */
float Battery_GetVoltage(void);

/**
 * @brief 查询当前是否判定为充电中
 * @retval true  = 正在充电 (电压 ≥ 4.10V 并连续 2 次确认)
 *         false = 未充电 (电压 < 4.05V 并连续 2 次确认)
 *
 * @note  采用 50mV 滞回 + 2 次连续确认, 避免临界电压频繁跳变
 *        局限: 充满但未插充电器的电池端电压也 ≥ 4.1V, 电压法无法 100% 区分
 */
bool Battery_IsCharging(void);

/* ======================== NTC 热敏电阻 ======================== */

/**
 * @brief 根据最近一次 ADC 原始值反推 NTC 电阻值 (Ω)
 * @retval NTC 当前电阻, 开路(ADC=0) 返回极大值, 短路(ADC=4095) 返回 0
 */
float NTC_GetResistance(void);

/**
 * @brief 根据 B 值公式计算 NTC 当前温度 (°C)
 * @retval 温度值; 开路时返回 +150°C (超上限), 短路时返回 -60°C (超下限)
 *         调用方应将 ±80°C 外的结果视为无效
 */
float NTC_GetTemperature(void);

#endif /* __ALARM_H */
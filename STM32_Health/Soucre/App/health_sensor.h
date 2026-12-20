/**
 * @file    health_sensor.h
 * @brief   MAX30102 心率血氧传感器采样调度模块
 *
 * 职责:
 *   - 以 HR_SAMPLE_MS 节拍轮询 MAX30102, 每次只读一帧, 非阻塞;
 *   - 维护 HR_BUF_LEN 长度的 IR/Red 样本窗口, 采满或超时后结算;
 *   - 结算时调用 MAX30102_Compute, 结果推给 DashMgr;
 *   - 传感器掉线时按 HR_RETRY_MS 自动重试初始化;
 *   - 接触检测: 手指刚放上时重置窗口起点, 避免混帧。
 *
 * 依赖: max30102 (底层驱动) / dash_manager (接收结果和 PPG 波形)
 */
#ifndef __HEALTH_SENSOR_H
#define __HEALTH_SENSOR_H

#include "main.h"
#include <stdint.h>
#include <stdbool.h>

typedef void (*HealthSensor_WaveCb_t)(uint32_t ir);

/**
 * @brief 初始化传感器并尝试启动采样
 * @retval true  = 初始化成功
 *         false = I2C 通信失败, 主循环会自动重试
 */
bool HealthSensor_Init(void);

/**
 * @brief 主循环周期调用: 采样 + 结算 + 重试, 全部非阻塞
 * @param now HAL_GetTick() 当前时刻, 由调用方传入
 */
void HealthSensor_Task(uint32_t now);

/** @brief 查询传感器是否在线 (最近一次 Init/Retry 成功) */
bool HealthSensor_IsOnline(void);

/** @brief 当前是否检测到手指接触 */
bool HealthSensor_IsContact(void);

/**
 * @brief 注册 IR 原始样本输出回调 (供 net_app 组批发送)
 *        调用方传 NULL 可取消回调
 */
void HealthSensor_SetWaveCb(HealthSensor_WaveCb_t cb);

#endif /* __HEALTH_SENSOR_H */

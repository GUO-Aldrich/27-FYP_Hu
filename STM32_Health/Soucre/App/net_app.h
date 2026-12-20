/**
 * @file    net_app.h
 * @brief   ESP8266 TCP 应用层协议 —— 下行解析 / 帧回复 / 数据上报
 *
 * 职责:
 *   - 维护 health_proto 二进制帧状态机 (粘包/半包处理);
 *   - 读取 TCP 下行数据, 交给状态机解析, 分发到文本行或二进制帧回调;
 *   - 回复 App 的 HELLO/PING/COMMAND (不在解析回调内直接发送, 回到主循环后);
 *   - 新客户端接入时主动发送设备 HELLO 帧;
 *   - 周期推送 ENV/VITALS/WAVE 三种二进制帧, 以及兼容 DebugWeb 的 JSON 行。
 *
 * 解耦: 波形样本通过 HealthSensor_SetWaveOutCb 回调推给本模块,
 *       本模块不直接 include max30102。
 */
#ifndef __NET_APP_H
#define __NET_APP_H

#include "main.h"
#include <stdint.h>

/** @brief 初始化: 注册 health_proto 解析器, 清零内部状态 */
void NetApp_Init(void);

/** @brief 主循环调用: 读 TCP 下行 + 解析 + 触发回复 / 数据上报 */
void NetApp_Task(uint32_t now);

/** @brief health_sensor 通过回调喂波形样本, 本函数是回调实际执行者 */
void NetApp_FeedWave(uint32_t ir_value);

#endif /* __NET_APP_H */

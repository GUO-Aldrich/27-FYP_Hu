/**
 * @file    app_config.h
 * @brief   应用层全局配置宏 —— 采样参数 / 网络参数 / 协议参数统一在此集中管理
 *
 * 其他 App 子模块 (ui_manager / health_sensor / net_app) 都 include 本文件,
 * 避免宏散落在 main.c 各处导致难以查找和调整。
 */
#ifndef __APP_CONFIG_H
#define __APP_CONFIG_H

#include "main.h"

/* ======================== MAX30102 采样参数 ======================== */
#define HR_BUF_LEN         200U    /* 单窗采样点数: 50Hz 下 4s, 覆盖 3 个以上脉搏周期 */
#define HR_SAMPLE_MS       10U     /* 采样轮询间隔 (ms): 快于 50Hz (20ms/点), FIFO 才会被取空 */
#define HR_WINDOW_TIMEOUT  6000U   /* 窗口最长等待时间 (ms), 采不满也按已有样本结算, 保证有反馈 */
#define HR_RETRY_MS        5000U   /* 传感器掉线后的重试周期 (ms) */

/* ======================== 网络 / 协议参数 ======================== */
#define NET_LINE_BUF_SIZE        160U  /* 一条下行文本/JSON 命令的最大缓存长度 */
#define NET_WAVE_BATCH           25U   /* 每 25 个 IR 样本组一帧 WAVE (50Hz 下约 500ms) */
#define NET_WAVE_FLUSH_MS        500U  /* 样本不足一批时的最长打包等待 */
#define NET_TELEMETRY_PERIOD_MS  2000U /* ENV + VITALS 二进制帧合并上报周期 */
#define NET_JSON_PERIOD_MS       2000U /* 兼容旧端/DebugWeb 的 JSON 上报周期 */
#define NET_TX_TIMEOUT_MS        1000U /* 单次 TCP AT 发送等待上限，避免异常时长时间卡 UI */
#define NET_TX_BACKOFF_MS        1500U /* TCP 发送失败后的退避时间，期间丢弃周期数据 */
#define NET_JSON_BUF_SIZE        192U  /* 当前 JSON 字段最坏约 153B */
#define NET_TX_PACKET_SIZE       384U  /* ENV+VITALS+JSON+WAVE 静态核算约 296B, 留余量 */
#define NET_DEVICE_NAME          "STM32_HEALTH" /* HELLO 帧里上报的设备名 */

/* ======================== UI 参数 ======================== */
#define UI_HINT_X          20      /* 底部按键提示文字的起始 x 坐标 */

#endif /* __APP_CONFIG_H */

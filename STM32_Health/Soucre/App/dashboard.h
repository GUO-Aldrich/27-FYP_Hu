/**
 * @file    dashboard.h
 * @brief   健康监测仪表盘绘制层 (ST7789V, 320x240 横屏)
 *
 * 界面分区 (320x240, Rotation=1):
 *   ┌─────────────────────────────────────────────┐
 *   │ HEALTH/DASH          WIFI [bat] 1/4          │ 18px HUD 顶栏
 *   ├──────────┬──────────┬───────────────────────┤
 *   │  HR      │  OXYGEN  │ BODY                  │ 三张体征卡
 *   ├──────────┴──────────┴───────────────────────┤
 *   │ PPG WAVE IR  50HZ 4S 200PT   LIVE/NO FINGER │ 波形主轨 + 采样/接触状态
 *   ├──────────────┬──────────────────────────────┤
 *   │ INDOOR ENV   │ ALARM OUTPUT: RED/YEL/BEEP    │ 环境 + 横向报警芯片
 *   └──────────────┴──────────────────────────────┘
 *   A DASH / B CLK / C WIFI 与 1/4 页点位于 220px 底栏。
 *
 * 本层只负责"画", 不采样; 数据由 dash_manager.c 推送.
 * 所有文本绘制走"缓存比较 + 定宽字段重绘", 内容不变不刷屏, 无残影.
 */
#ifndef __DASHBOARD_H
#define __DASHBOARD_H

#include "main.h"
#include "st7789v.h"
#include <stdint.h>
#include <stdbool.h>

/* 波形窗口采样点数: 与主循环 MAX30102 窗口一致 (50Hz * 4s) */
#define DASH_WAVE_SAMPLES   200U

/* ---- 配色 (与 CLK/ESP/SYS 共用深空 HUD 底色, 体征色做功能分区) ---- */
#define DASH_COL_BG         0x08C4U  /* #081B24 深空蓝底 */
#define DASH_COL_CARD       0x0926U  /* #0C2630 卡片底 */
#define DASH_COL_INNER      0x00A3U  /* #07151B 波形/芯片内嵌底 */
#define DASH_COL_BORDER     0x1A0AU  /* #1C4250 卡片描边/分隔线 */
#define DASH_COL_LABEL      0x7CF5U  /* #7F9FAB 标签 / 单位灰蓝 */
#define DASH_COL_WHITE      0xEFDFU  /* #E8FBFF 主文字 */
#define DASH_COL_PLOT_BG    DASH_COL_INNER
#define DASH_COL_GRID       DASH_COL_BORDER
#define DASH_COL_HR         0xFA6FU  /* #FF4D7D 心率/页面主强调 */
#define DASH_COL_SPO2       0x273FU  /* #27E6FF 血氧/波形青 */
#define DASH_COL_BODY       0xFE07U  /* #FFC23B 体温琥珀 */
#define DASH_COL_ENV        0x47F1U  /* #45FF8A 环境绿 */
#define DASH_COL_WIFI_OK    DASH_COL_ENV
#define DASH_COL_WIFI_WAIT  DASH_COL_BODY

/* WiFi 状态 (与 esp8266 层的 ESP_WiFiState_t 取值保持一致) */
#define DASH_WIFI_OFF         0U
#define DASH_WIFI_CONNECTING  1U
#define DASH_WIFI_CONNECTED   2U

/** 界面显示的传感器数据 (由 dash_manager 维护) */
typedef struct {
    float   bpm;            /* 心率, 次/分 */
    float   spo2;           /* 血氧, % */
    float   body_temp;      /* 人体体温, °C (NTC) */
    float   env_temp;       /* 环境温度, °C (AHT20) */
    float   humidity;       /* 环境湿度, %RH (AHT20) */
    uint8_t battery_pct;    /* 电量 0~100 */
    uint8_t wifi_state;     /* WiFi 连接状态, 取 DASH_WIFI_xxx */
    bool    charging;       /* 锂电池是否处于充电状态 */
    bool    sensor_valid;   /* 心率血氧是否有效 */
    bool    body_valid;     /* 体温读数是否有效 */
} Dash_SensorData_t;

/** @brief 清屏并绘制静态框架 (卡片 / 标签 / 单位 / 网格), 上电调用一次 */
void Dashboard_Init(void);

/** @brief 右上角 WiFi 状态文本 (仪表盘顶栏坐标, 内部做状态缓存) */
void Dashboard_DrawWifi(uint8_t state);

/** @brief 右上角电池图标 + 百分比; 充电时隐藏百分比并改画闪电 */
void Dashboard_DrawBattery(uint8_t pct, bool charging);

/**
 * @brief  在任意页面顶栏绘制 WiFi 状态 (无缓存, 调用方自行做变化检测)
 * @param  bat_x 右侧电池图标的左上角 x 坐标, WiFi 字段排在它左边
 * @param  y     文本顶部 y 坐标
 * @param  bg    顶栏背景色 (仪表盘深蓝 / 时钟页黑色)
 */
void Dashboard_DrawWifiAt(uint16_t bat_x, uint16_t y, uint8_t state, uint16_t bg);

/**
 * @brief  在任意页面右上角绘制电池状态 (无缓存, 调用方自行做变化检测)
 * @param  frame_col 电池外框/百分比颜色
 * @param  bg        状态区背景色
 */
void Dashboard_DrawBatteryAt(uint16_t x, uint16_t y, uint8_t pct, bool charging,
                             uint16_t frame_col, uint16_t bg);

/** @brief 心率 / 血氧数值卡 */
void Dashboard_DrawVitals(float bpm, float spo2, bool valid);

/** @brief 人体体温数值卡 (valid=false 显示 "--") */
void Dashboard_DrawBodyTemp(float temp, bool valid);

/** @brief 环境温度 / 湿度数值卡 */
void Dashboard_DrawEnv(float temp, float humidity);

/**
 * @brief  开始一次波形扫描: 清空绘图区并把纵轴量程定为 ±ac_full_scale
 * @param  ac_full_scale 半量程 (IR 交流分量, 单位 LSB), 由上层按峰值自适应给出
 * @note   只在扫描开始/量程变化时调用 (会清屏); 之后用 Dashboard_WaveAppend 增量补点
 */
void Dashboard_WaveBegin(int32_t ac_full_scale);

/**
 * @brief  追加绘制新采集的波形点 (不清屏, 不会闪烁)
 * @param  buf 交流分量样本 (ir - 慢速基线, 单位 LSB)
 * @param  len 已采集到的总点数, 只画上次调用之后新增的部分
 */
void Dashboard_WaveAppend(const int16_t *buf, uint16_t len);

/**
 * @brief  把波形区清空, 并在中间画一条平直基线
 * @note   手指未接触时调用: 表示没有脉搏信号, 波形保持平直
 */
void Dashboard_WaveFlat(void);

/**
 * @brief  绘制报警输出状态卡 (右下卡片)
 * @param  red_on     红灯当前亮灭 (读自 LED_RED 引脚)
 * @param  yellow_on  黄灯当前亮灭 (读自 LED_YELLOW 引脚)
 * @param  beep_on    蜂鸣器当前鸣叫状态 (读自 BEEP 引脚)
 * @note   内部带状态缓存, 只有状态变化才重绘
 */
void Dashboard_DrawAlarmStatus(bool red_on, bool yellow_on, bool beep_on);

#endif /* __DASHBOARD_H */
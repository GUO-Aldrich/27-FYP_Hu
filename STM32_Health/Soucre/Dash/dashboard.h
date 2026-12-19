/**
 * @file    dashboard.h
 * @brief   健康监测仪表盘绘制层 (ST7789V, 320x240 横屏)
 *
 * 界面分区 (320x240, Rotation=1):
 *   ┌─────────────────────────────────────────────┐
 *   │ 12:34:56        2026-12-17          [====]88%│  顶栏
 *   ├───────────┬───────────┬─────────────────────┤
 *   │    HR     │   SpO2    │      BODY           │  第一行: 心率 / 血氧 / 体温
 *   ├───────────┴───────────┴─────────────────────┤
 *   │            PPG WAVE (IR)  4s                │  中间: PPG 曲线
 *   ├───────────────────────┬─────────────────────┤
 *   │  ENV  T25.6C H48.5%   │  BODY TEMP REC      │  底部: 环境温湿度 / 体温趋势
 *   └───────────────────────┴─────────────────────┘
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
/* 体温记录点数: 每 10s 记一条, 24 点 = 最近 4 分钟 */
#define DASH_REC_POINTS     24U

/* ---- 配色 (RGB565) ---- */
#define DASH_COL_BG         0x0884   /* 深蓝底 */
#define DASH_COL_CARD       0x1107   /* 卡片底 */
#define DASH_COL_BORDER     0x2A4E   /* 卡片描边 */
#define DASH_COL_LABEL      0x8D39   /* 标签 / 单位灰蓝 */
#define DASH_COL_PLOT_BG    0x0041   /* 曲线区底 */
#define DASH_COL_GRID       0x1948   /* 网格线 */
#define DASH_COL_HR         0xFA49   /* 心率 红 */
#define DASH_COL_SPO2       0x269D   /* 血氧 青 */
#define DASH_COL_BODY       0xFD84   /* 体温 琥珀 */
#define DASH_COL_ENV        0x3693   /* 环境 绿 */
#define DASH_COL_TREND      0xFD84   /* 体温趋势 琥珀 */
#define DASH_COL_WIFI_OK    DASH_COL_SPO2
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

/** @brief 顶栏时间 HH:MM:SS (秒变化时重绘) */
void Dashboard_DrawTime(uint8_t hour, uint8_t minute, uint8_t second);

/** @brief 顶栏日期 YYYY-MM-DD (日期变化时重绘) */
void Dashboard_DrawDate(uint8_t year, uint8_t month, uint8_t day);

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
 * @brief  绘制 PPG 波形
 * @param  buf  按时间先后排列的 IR 采样值
 * @param  len  样本数 (<= DASH_WAVE_SAMPLES)
 * @note   x 轴固定按 DASH_WAVE_SAMPLES 等分, 样本不足时从左向右生长, 满窗后整屏滚动
 */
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
 * @brief  绘制人体体温记录趋势
 * @param  hist   按时间先后排列的体温记录
 * @param  count  记录条数 (<= DASH_REC_POINTS)
 */
void Dashboard_DrawTempTrend(const float *hist, uint8_t count);

#endif /* __DASHBOARD_H */

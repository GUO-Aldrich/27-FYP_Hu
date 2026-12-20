/**
 * @file    alarm.c
 * @brief   报警输出 + ADC 采样 + NTC 温度 + 电池电压 —— 共用实现
 *
 * 本文件逻辑上分四块 (参见 alarm.h 顶部), 历史原因合并。
 * 所有 ADC / GPIO / HAL 依赖均通过 alarm.h 暴露给外部。
 */
#include "alarm.h"
#include "adc.h"
#include <math.h>

/* ======================== HAL 外设句柄 ======================== */
extern ADC_HandleTypeDef hadc1;

/* ======================== ADC 硬件参数 ======================== */

#define ADC_VREF         3.40f       /**< MCU ADC 参考电压 (V), 实测值 */
#define ADC_RESOLUTION   4096.0f     /**< 12-bit ADC 满量程计数 */
#define ADC_LSB          (ADC_VREF / ADC_RESOLUTION)  /**< 每 LSB 对应电压 (V) */

/* ======================== NTC 热敏电阻参数 ======================== */

/* NTC 分压电路: NTC(下端) 与 10.7kΩ 固定电阻(上端) 串联分压, ADC 读中点
 * 中点电压 V_adc = VCC * R_ntc / (R_fixed + R_ntc)
 * 反推 R_ntc = R_fixed * ADC / (ADC_MAX - ADC)
 */
#define NTC_FIXED_R      10700.0f    /**< 分压固定电阻 (Ω), 1% 精度 */
#define NTC_B_VALUE      3950.0f     /**< NTC B 值常数 (25°C ~ 50°C 拟合) */
#define NTC_R0           10000.0f    /**< NTC 在 25°C 时的标称电阻 (Ω) */
#define NTC_T0_K         298.15f     /**< 25°C 对应的绝对温度 (开尔文) */
#define NTC_ADC_MAX      4095.0f     /**< ADC 满量程, 用于 R_ntc 反推 */

/* NTC 开路/短路判定阈值:
 *   raw <= NTC_RAW_OPEN      → NTC 开路 (电阻无穷大, 中点电压 ≈ 0V)
 *   raw >= NTC_RAW_SHORT     → NTC 短路 (电阻 ≈ 0, 中点电压 ≈ VCC)
 * 正常人体体温 30~45°C 对应的 ADC 原始值约 1800~2600
 */
#define NTC_RAW_OPEN     1.0f        /**< ADC 原始值 ≤ 此值视为开路 */
#define NTC_RAW_SHORT    4094.0f     /**< ADC 原始值 ≥ 此值视为短路 */
#define NTC_TEMP_OPEN_C  150.0f      /**< 开路时返回的温度 (°C, 超上限, 调用方应视为无效) */
#define NTC_TEMP_SHORT_C -60.0f      /**< 短路时返回的温度 (°C, 超下限, 调用方应视为无效) */

/* ======================== 锂电池参数 ======================== */

/* 电池分压: 2:1 (上端 R=100k, 下端 R=100k), 真实电压 = ADC 电压 * BAT_DIV_RATIO
 * 4.2V 满电 → ADC 分压 2.1V → 约 2534 ADC LSB, 不会超 3.4V VREF
 */
#define BAT_DIV_RATIO    2.0f

/* 充电状态判定 (电压阈值 + 50mV 滞回 + 2 次连续确认):
 *   非充电状态: vbat ≥ 4.10V 且连续 2 次 → 切入充电
 *   充电状态:   vbat < 4.05V 且连续 2 次 → 切出充电
 * 局限: 电压法无法区分"正在充电"和"充满但未插充电器"(两者端电压都 ≥ 4.1V)
 * 解决办法: 硬件上增加 CHRG 引脚 (TP4056 等充电芯片可提供), 软件直接读 GPIO
 */
#define BAT_CHARGE_ON_V          4.10f   /**< 充电状态进入阈值 (V) */
#define BAT_CHARGE_OFF_V         4.05f   /**< 充电状态退出阈值 (V, 比 ON 低 50mV 做滞回) */
#define BAT_CHARGE_CONFIRM_CNT   2U      /**< 连续满足阈值多少次才切换 (防抖动) */

/* ======================== 静态缓存 ======================== */

static uint16_t adc_raw_temp;         /**< 最近一次 NTC 通道 (PA6) ADC 原始值 */
static uint16_t adc_raw_bat;          /**< 最近一次电池分压通道 (PA4) ADC 原始值 */

/* 充电状态机: 两个计数器交替使用, 每次 ADC_Scan 推进一次判定 */
static bool battery_charging = false;  /**< 当前是否判定为充电中 */
static uint8_t charge_on_cnt = 0;      /**< 连续满足 ON 阈值的次数 */
static uint8_t charge_off_cnt = 0;     /**< 连续满足 OFF 阈值的次数 */

/* ==================================================================
 *  内部工具
 * ================================================================== */

/**
 * @brief 读取并转换指定 ADC 通道 (轮询模式, 非 DMA)
 * @param  channel  ADC_CHANNEL_xxx (如 ADC_CHANNEL_4 / ADC_CHANNEL_6)
 * @retval ADC 原始值 [0..4095]; HAL 错误时返回 0 (调用方应检查电压是否合理)
 *
 * @note  每调用一次会重配 ADC 通道, 然后启动轮询转换; 耗时约 100μs/次
 */
static uint16_t ADC_ReadChannel(uint32_t channel)
{
    ADC_ChannelConfTypeDef sConfig = {0};
    sConfig.Channel      = channel;
    sConfig.Rank         = ADC_REGULAR_RANK_1;
    sConfig.SamplingTime = ADC_SAMPLETIME_239CYCLES_5;  /**< 长采样时间, 高阻抗输入更准确 */

    if (HAL_ADC_ConfigChannel(&hadc1, &sConfig) != HAL_OK) return 0U;
    if (HAL_ADC_Start(&hadc1) != HAL_OK) return 0U;
    if (HAL_ADC_PollForConversion(&hadc1, 100) != HAL_OK)
    {
        HAL_ADC_Stop(&hadc1);
        return 0U;
    }

    uint16_t val = HAL_ADC_GetValue(&hadc1);
    HAL_ADC_Stop(&hadc1);
    return val;
}

/**
 * @brief 电池充电状态机推进一次
 * @param  vbat 当前测得的真实电池电压 (V)
 * @note  在 ADC_Scan 内部调用, 根据电压阈值 + 滞回 + 连续确认更新 battery_charging
 */
static void charge_state_update(float vbat)
{
    if (!battery_charging)
    {
        /* 非充电 → 待进入充电: 电压持续 ≥ ON 阈值 */
        if (vbat >= BAT_CHARGE_ON_V)
        {
            if (charge_on_cnt < 0xFFU) charge_on_cnt++;
            if (charge_on_cnt >= BAT_CHARGE_CONFIRM_CNT)
            {
                battery_charging = true;
                charge_off_cnt = 0U;
            }
        }
        else
        {
            charge_on_cnt = 0U;
        }
    }
    else
    {
        /* 充电 → 待退出充电: 电压持续 < OFF 阈值 */
        if (vbat < BAT_CHARGE_OFF_V)
        {
            if (charge_off_cnt < 0xFFU) charge_off_cnt++;
            if (charge_off_cnt >= BAT_CHARGE_CONFIRM_CNT)
            {
                battery_charging = false;
                charge_on_cnt = 0U;
            }
        }
        else
        {
            charge_off_cnt = 0U;
        }
    }
}

/* ==================================================================
 *  报警输出
 * ================================================================== */

/* ---- 蜂鸣器 (高电平响, 与 LED 极性相反) ---- */
void BEEP_On(void)        { HAL_GPIO_WritePin(BEEP_GPIO_Port, BEEP_Pin, GPIO_PIN_SET); }
void BEEP_Off(void)       { HAL_GPIO_WritePin(BEEP_GPIO_Port, BEEP_Pin, GPIO_PIN_RESET); }
void BEEP_Toggle(void)    { HAL_GPIO_TogglePin(BEEP_GPIO_Port, BEEP_Pin); }

/* ---- 红色 LED (低电平亮: 硬件共阳接法, 内部拉低即导通) ---- */
void LED_Red_On(void)     { HAL_GPIO_WritePin(LED_RED_GPIO_Port, LED_RED_Pin, GPIO_PIN_RESET); }
void LED_Red_Off(void)    { HAL_GPIO_WritePin(LED_RED_GPIO_Port, LED_RED_Pin, GPIO_PIN_SET); }
void LED_Red_Toggle(void) { HAL_GPIO_TogglePin(LED_RED_GPIO_Port, LED_RED_Pin); }

/* ---- 黄色 LED (低电平亮, 与红色 LED 相同) ---- */
void LED_Yellow_On(void)     { HAL_GPIO_WritePin(LED_YELLOW_GPIO_Port, LED_YELLOW_Pin, GPIO_PIN_RESET); }
void LED_Yellow_Off(void)    { HAL_GPIO_WritePin(LED_YELLOW_GPIO_Port, LED_YELLOW_Pin, GPIO_PIN_SET); }
void LED_Yellow_Toggle(void) { HAL_GPIO_TogglePin(LED_YELLOW_GPIO_Port, LED_YELLOW_Pin); }

void Alarm_Set(uint8_t red, uint8_t yellow, uint8_t beep)
{
    if (red)       LED_Red_On();
    else           LED_Red_Off();
    if (yellow)    LED_Yellow_On();
    else           LED_Yellow_Off();
    if (beep)      BEEP_On();
    else           BEEP_Off();
}

void Alarm_Stop(void)
{
    LED_Red_Off();
    LED_Yellow_Off();
    BEEP_Off();
}

/* ==================================================================
 *  ADC 采样
 * ================================================================== */

void ADC_Scan(void)
{
    /* PA6 = ADC_CHANNEL_6 → NTC 分压中点; PA4 = ADC_CHANNEL_4 → 电池分压中点 */
    adc_raw_temp = ADC_ReadChannel(ADC_CHANNEL_6);
    adc_raw_bat  = ADC_ReadChannel(ADC_CHANNEL_4);

    /* 充电状态机推进一次 (2 秒一个节拍, 2 次确认 → 最坏 4 秒完成切换) */
    charge_state_update(Battery_GetVoltage());
}

uint16_t ADC_GetTempRaw(void) { return adc_raw_temp; }
uint16_t ADC_GetBatRaw(void)  { return adc_raw_bat; }

float ADC_GetTempVoltage(void) { return (float)adc_raw_temp * ADC_LSB; }
float ADC_GetBatVoltage(void)  { return (float)adc_raw_bat  * ADC_LSB; }

/* ==================================================================
 *  锂电池
 * ================================================================== */

float Battery_GetVoltage(void) { return ADC_GetBatVoltage() * BAT_DIV_RATIO; }
bool  Battery_IsCharging(void) { return battery_charging; }

/* ==================================================================
 *  NTC 热敏电阻
 * ================================================================== */

float NTC_GetResistance(void)
{
    float raw = (float)adc_raw_temp;

    /* 开路保护: raw ≈ 0 对应 R_ntc ≈ ∞, 返回极大值让调用方容易识别 */
    if (raw <= NTC_RAW_OPEN) return 1e9f;
    /* 短路保护: raw ≈ 满量程对应 R_ntc ≈ 0 */
    if (raw >= NTC_RAW_SHORT) return 0.0f;

    return NTC_FIXED_R * raw / (NTC_ADC_MAX - raw);
}

/**
 * @brief 用 B 值公式把 NTC 电阻换算成温度
 *
 * 公式: 1/T_kelvin = 1/T0 + (1/B) * ln(R_ntc / R0)
 *       T_celsius = T_kelvin - 273.15
 */
float NTC_GetTemperature(void)
{
    float raw = (float)adc_raw_temp;

    /* 开路: ADC ≈ 0 → R_ntc ≈ ∞ → 温度趋于 0K (-273°C); 截断为 150°C 让调用方一眼看出是异常 */
    if (raw <= NTC_RAW_OPEN)  return NTC_TEMP_OPEN_C;
    /* 短路: ADC ≈ 4095 → R_ntc ≈ 0 → 温度趋于 ∞; 截断为 -60°C */
    if (raw >= NTC_RAW_SHORT) return NTC_TEMP_SHORT_C;

    float r_ntc = NTC_FIXED_R * raw / (NTC_ADC_MAX - raw);
    float t_k   = 1.0f / (1.0f / NTC_T0_K + logf(r_ntc / NTC_R0) / NTC_B_VALUE);
    return t_k - 273.15f;
}
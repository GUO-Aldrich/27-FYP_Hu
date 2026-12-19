#include "alarm.h"
#include "adc.h"
#include <math.h>

extern ADC_HandleTypeDef hadc1;

#define ADC_VREF         3.40f
#define ADC_RESOLUTION   4096.0f
#define ADC_LSB          (ADC_VREF / ADC_RESOLUTION)

#define NTC_FIXED_R      10700.0f
#define NTC_B_VALUE      3950.0f
#define NTC_R0           10000.0f
#define NTC_T0_K         298.15f
#define NTC_ADC_MAX      4095.0f

#define BAT_DIV_RATIO    2.0f

/* ---- 充电状态电压阈值 (实测不准时可通过串口打印的 BAT x.xxV 校准) ----
 * 硬件未接充电芯片的 CHRG/STD 状态脚, 只能按电池端电压做启发式判断.
 * 进入/退出使用迟滞, 并连续多次 ADC 扫描确认, 防止临界电压导致图标跳变.
 * 局限: 充满但未插充电器的电池也可能高于 BAT_CHARGE_ON_V, 电压法无法100%区分.
 */
#define BAT_CHARGE_ON_V          4.10f
#define BAT_CHARGE_OFF_V         4.05f
#define BAT_CHARGE_CONFIRM_CNT   2U

static uint16_t adc_raw_temp;
static uint16_t adc_raw_bat;

static bool battery_charging = false;
static uint8_t charge_on_cnt = 0;
static uint8_t charge_off_cnt = 0;

static uint16_t ADC_ReadChannel(uint32_t channel)
{
    ADC_ChannelConfTypeDef sConfig = {0};
    sConfig.Channel = channel;
    sConfig.Rank = ADC_REGULAR_RANK_1;
    sConfig.SamplingTime = ADC_SAMPLETIME_239CYCLES_5;
    HAL_ADC_ConfigChannel(&hadc1, &sConfig);

    HAL_ADC_Start(&hadc1);
    HAL_ADC_PollForConversion(&hadc1, 100);
    uint16_t val = HAL_ADC_GetValue(&hadc1);
    HAL_ADC_Stop(&hadc1);
    return val;
}

void BEEP_On(void)        { HAL_GPIO_WritePin(BEEP_GPIO_Port, BEEP_Pin, GPIO_PIN_SET); }
void BEEP_Off(void)       { HAL_GPIO_WritePin(BEEP_GPIO_Port, BEEP_Pin, GPIO_PIN_RESET); }
void BEEP_Toggle(void)    { HAL_GPIO_TogglePin(BEEP_GPIO_Port, BEEP_Pin); }

void LED_Red_On(void)     { HAL_GPIO_WritePin(LED_RED_GPIO_Port, LED_RED_Pin, GPIO_PIN_RESET); }
void LED_Red_Off(void)    { HAL_GPIO_WritePin(LED_RED_GPIO_Port, LED_RED_Pin, GPIO_PIN_SET); }
void LED_Red_Toggle(void) { HAL_GPIO_TogglePin(LED_RED_GPIO_Port, LED_RED_Pin); }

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

void ADC_Scan(void)
{
    adc_raw_temp = ADC_ReadChannel(ADC_CHANNEL_6);
    adc_raw_bat  = ADC_ReadChannel(ADC_CHANNEL_4);

    /* 电压阈值 + 迟滞 + 连续确认; 调用周期通常为 2s (RTC 页可能为 10s) */
    float vbat = Battery_GetVoltage();
    if (!battery_charging)
    {
        if (vbat >= BAT_CHARGE_ON_V)
        {
            if (charge_on_cnt < 0xFFU) charge_on_cnt++;
            if (charge_on_cnt >= BAT_CHARGE_CONFIRM_CNT)
            {
                battery_charging = true;
                charge_off_cnt = 0;
            }
        }
        else
        {
            charge_on_cnt = 0;
        }
    }
    else
    {
        if (vbat < BAT_CHARGE_OFF_V)
        {
            if (charge_off_cnt < 0xFFU) charge_off_cnt++;
            if (charge_off_cnt >= BAT_CHARGE_CONFIRM_CNT)
            {
                battery_charging = false;
                charge_on_cnt = 0;
            }
        }
        else
        {
            charge_off_cnt = 0;
        }
    }
}

uint16_t ADC_GetTempRaw(void) { return adc_raw_temp; }
uint16_t ADC_GetBatRaw(void)  { return adc_raw_bat; }

float ADC_GetTempVoltage(void) { return (float)adc_raw_temp * ADC_LSB; }
float ADC_GetBatVoltage(void)  { return (float)adc_raw_bat  * ADC_LSB; }

float Battery_GetVoltage(void) { return ADC_GetBatVoltage() * BAT_DIV_RATIO; }

bool Battery_IsCharging(void) { return battery_charging; }

float NTC_GetTemperature(void)
{
    uint16_t raw = adc_raw_temp;
    if (raw <= 1)          return 150.0f;
    if (raw >= 4094)       return -60.0f;

    float r_ntc = NTC_FIXED_R * (float)raw / (NTC_ADC_MAX - (float)raw);
    float t_k   = 1.0f / (1.0f / NTC_T0_K + logf(r_ntc / NTC_R0) / NTC_B_VALUE);
    return t_k - 273.15f;
}
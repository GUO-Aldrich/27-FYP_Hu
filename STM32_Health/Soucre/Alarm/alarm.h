#ifndef __ALARM_H
#define __ALARM_H

#include "main.h"
#include <stdint.h>
#include <stdbool.h>

#define ALARM_ON     1
#define ALARM_OFF    0

void BEEP_On(void);
void BEEP_Off(void);
void BEEP_Toggle(void);

void LED_Red_On(void);
void LED_Red_Off(void);
void LED_Red_Toggle(void);

void LED_Yellow_On(void);
void LED_Yellow_Off(void);
void LED_Yellow_Toggle(void);

void Alarm_Set(uint8_t red, uint8_t yellow, uint8_t beep);
void Alarm_Stop(void);

void   ADC_Scan(void);
uint16_t ADC_GetTempRaw(void);
uint16_t ADC_GetBatRaw(void);
float  ADC_GetTempVoltage(void);
float  ADC_GetBatVoltage(void);
float  Battery_GetVoltage(void);

/* 充电/外部供电状态 (电压阈值+滞回判断; 详见 alarm.c 阈值说明) */
bool   Battery_IsCharging(void);

float  NTC_GetResistance(void);
float  NTC_GetTemperature(void);

#endif /* __ALARM_H */
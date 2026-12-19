#ifndef __AHT20_H
#define __AHT20_H

#include "main.h"
#include "i2c.h"
#include <stdint.h>
#include <stdbool.h>

/* AHT20 所使用的 I2C 外设句柄 (CubeMX 生成的 hi2c2) */
#define AHT20_I2C_HANDLE    hi2c2

/* I2C 写地址 = 7 位从机地址 0x38 左移 1 位 (HAL 库不包含读写位) */
#define AHT20_ADDR          0x70

/* AHT20 命令字 */
#define AHT20_CMD_SOFTRESET 0xBA   /* 软复位 */
#define AHT20_CMD_INIT      0xBE   /* 初始化 (使能校准) */
#define AHT20_CMD_MEASURE   0xAC   /* 触发测量 */

/**
 * @brief AHT20 一次测量的结果数据
 */
typedef struct
{
    float    temperature;      /* 换算后的温度, 单位 °C */
    float    humidity;         /* 换算后的相对湿度, 单位 %RH */
    uint32_t raw_humidity;     /* 20 位原始湿度值 (0 ~ 2^20-1) */
    uint32_t raw_temperature;  /* 20 位原始温度值 (0 ~ 2^20-1) */
    uint8_t  status;           /* 读取到的状态寄存器值 */
    bool     valid;            /* 数据是否有效 */
} AHT20_Data_t;

/** @brief 初始化 AHT20 并确认校准完成, 应在测量前调用 */
HAL_StatusTypeDef AHT20_Init(void);

/** @brief 触发一次测量, 将结果写入 data */
HAL_StatusTypeDef AHT20_Read(AHT20_Data_t *data);

/** @brief 读取一次并通过 printf 打印温湿度, 调试用 */
HAL_StatusTypeDef AHT20_Print(void);

/** @brief 软复位传感器, 复位后需重新调用 AHT20_Init */
HAL_StatusTypeDef AHT20_Reset(void);

#endif /* __AHT20_H */
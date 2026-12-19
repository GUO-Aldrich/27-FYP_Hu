/**
 * @file    aht20.c
 * @brief   AHT20 温湿度传感器驱动 (I2C 接口)
 *
 * 芯片: AHT20, 7 位 I2C 从机地址 0x38 (左移一位后写地址 = 0x70)
 * 测量分辨率: 湿度/温度均为 20 bit
 * 接口: HAL I2C (hi2c2), 详见 aht20.h 中的 AHT20_I2C_HANDLE
 */
#include "aht20.h"
#include <stdio.h>

/**
 * @brief  向 AHT20 写入命令字节序列 (内部辅助函数)
 * @param  cmd  命令缓冲区指针
 * @param  len  待发送字节数
 * @retval HAL 状态码
 */
static HAL_StatusTypeDef AHT20_WriteCmd(uint8_t *cmd, uint8_t len)
{
    return HAL_I2C_Master_Transmit(&AHT20_I2C_HANDLE, AHT20_ADDR, cmd, len, 100);
}

/**
 * @brief  从 AHT20 读取数据字节 (内部辅助函数)
 * @param  buf  接收缓冲区指针
 * @param  len  待接收字节数
 * @retval HAL 状态码
 */
static HAL_StatusTypeDef AHT20_ReadData(uint8_t *buf, uint8_t len)
{
    return HAL_I2C_Master_Receive(&AHT20_I2C_HANDLE, AHT20_ADDR, buf, len, 100);
}

/**
 * @brief  初始化 AHT20
 * @note   发送初始化命令 (0xBE 0x08 0x00) 使能校准;
 *         随后读取状态寄存器, 检查 CAL 位 (bit3 = 0x08),
 *         若未校准则软复位后重试一次, 仍失败返回 HAL_ERROR。
 * @retval HAL 状态码, HAL_OK 表示初始化且已校准
 */
HAL_StatusTypeDef AHT20_Init(void)
{
    /* 初始化命令: 0xBE(INIT) + 参数 0x08(使能校准) + 0x00 */
    uint8_t cmd[3] = { AHT20_CMD_INIT, 0x08, 0x00 };

    HAL_StatusTypeDef ret = AHT20_WriteCmd(cmd, 3);
    if (ret != HAL_OK) return ret;

    HAL_Delay(10);

    /* 读取 1 字节状态寄存器 */
    uint8_t status = 0;
    ret = AHT20_ReadData(&status, 1);
    if (ret != HAL_OK) return ret;

    /* 状态寄存器 bit3 (0x08) = CAL 校准使能位, 为 1 表示已校准 */
    if ((status & 0x08) == 0x00)
    {
        /* 未校准: 先软复位 (0xBA), 等待 50ms 后重新初始化 */
        ret = AHT20_WriteCmd((uint8_t[]){ AHT20_CMD_SOFTRESET }, 1);
        HAL_Delay(50);

        ret = AHT20_WriteCmd(cmd, 3);
        HAL_Delay(10);

        ret = AHT20_ReadData(&status, 1);
        if (ret != HAL_OK) return ret;

        /* 重试后仍未校准, 判定为故障 */
        if ((status & 0x08) == 0x00) return HAL_ERROR;
    }

    return HAL_OK;
}

/**
 * @brief  触发一次测量并读取温湿度
 * @param  data  输出参数, 存放原始值与换算后的物理量
 * @note   测量命令 0xAC 0x33 0x00; 典型测量时间 ≤ 80ms;
 *         返回 7 字节: [状态, 湿度高, 湿度中, 湿度低/温度高, 温度中, 温度低, CRC]。
 *         湿度 %RH = raw_humidity * 100 / 2^20
 *         温度  °C  = raw_temperature * 200 / 2^20 - 50
 * @retval HAL 状态码; data->valid 标识数据是否有效
 */
HAL_StatusTypeDef AHT20_Read(AHT20_Data_t *data)
{
    if (data == NULL) return HAL_ERROR;

    /* 触发测量: 0xAC(MEASURE) + 0x33 0x00 */
    HAL_StatusTypeDef ret = AHT20_WriteCmd((uint8_t[]){ AHT20_CMD_MEASURE, 0x33, 0x00 }, 3);
    if (ret != HAL_OK) return ret;

    /* 等待测量完成 (数据手册典型值 80ms) */
    HAL_Delay(80);

    uint8_t buf[7];
    ret = AHT20_ReadData(buf, 7);
    if (ret != HAL_OK) return ret;

    data->status    = buf[0];
    data->valid     = false;

    /* 状态寄存器 bit6 (0x40) = Busy 位, 为 1 表示仍在测量, 延时后重读 */
    if ((buf[0] & 0x40) != 0x00)
    {
        HAL_Delay(100);
        ret = AHT20_ReadData(buf, 7);
        if (ret != HAL_OK) return ret;
    }

    /* 全 0xFF 通常表示传感器无响应 / 总线异常 */
    if (buf[0] == 0xFF) return HAL_ERROR;

    /* 拼接 20 位原始值:
     * 湿度 = buf[1..2] + buf[3] 高 4 位
     * 温度 = buf[3] 低 4 位 + buf[4..5]
     * buf[6] 为 CRC, 本驱动未做校验 */
    data->raw_humidity    = ((uint32_t)buf[1] << 12) | ((uint32_t)buf[2] << 4) | (buf[3] >> 4);
    data->raw_temperature = (((uint32_t)buf[3] & 0x0F) << 16) | ((uint32_t)buf[4] << 8) | buf[5];

    /* 20 位满量程 = 2^20 = 1048576 */
    data->humidity    = (float)data->raw_humidity    * 100.0f / 1048576.0f;
    data->temperature = (float)data->raw_temperature * 200.0f / 1048576.0f - 50.0f;
    data->valid       = true;

    return HAL_OK;
}

/**
 * @brief  软复位 AHT20
 * @note   发送 0xBA, 复位后需重新初始化 (约 20ms)
 * @retval HAL 状态码
 */
HAL_StatusTypeDef AHT20_Reset(void)
{
    HAL_StatusTypeDef ret = AHT20_WriteCmd((uint8_t[]){ AHT20_CMD_SOFTRESET }, 1);
    if (ret != HAL_OK) return ret;
    HAL_Delay(20);
    return HAL_OK;
}

/**
 * @brief  读取一次并通过串口打印温湿度
 * @note   手动拆分整数/小数部分打印, 避免依赖 newlib-nano 的浮点 printf 支持
 * @retval HAL 状态码
 */
HAL_StatusTypeDef AHT20_Print(void)
{
    AHT20_Data_t data;
    HAL_StatusTypeDef ret = AHT20_Read(&data);

    if (ret != HAL_OK || !data.valid)
    {
        printf("AHT20 read failed\r\n");
        return HAL_ERROR;
    }

    /* 温度: 拆分整数与 1 位小数, 四舍五入 */
    int t_int = (int)data.temperature;
    int t_dec = (int)((data.temperature - t_int) * 10 + 0.5f);
    if (t_dec < 0) t_dec = -t_dec;

    /* 湿度: 拆分整数与 1 位小数, 四舍五入 */
    int h_int = (int)data.humidity;
    int h_dec = (int)((data.humidity - h_int) * 10 + 0.5f);
    if (h_dec < 0) h_dec = -h_dec;

    printf("Temp: %d.%d C, Hum: %d.%d %%\r\n", t_int, t_dec, h_int, h_dec);
    return HAL_OK;
}
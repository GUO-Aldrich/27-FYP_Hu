/**
 * @file    key.c
 * @brief   板载按键驱动 (KEY_A / KEY_B / KEY_C)
 *
 * 硬件: 按键一端接 GPIO, 另一端接 GND, GPIO 内部上拉
 *       -> 按下时读到低电平 (0), 释放时读到高电平 (1)
 *
 * 消抖: 每 KEY_DEBOUNCE_MS (20ms) 扫描一次, 以扫描周期作为软件消抖
 * 状态: KEY_RELEASE -> KEY_PRESS -> (按住超过 KEY_LONG_PRESS_MS) KEY_LONG_PRESS
 *       -> (释放) KEY_RELEASE, 形成完整闭环
 */
#include "key.h"

/** 按键对应的 GPIO 端口与引脚 (由 CubeMX 生成的宏定义) */
typedef struct {
    GPIO_TypeDef *port;
    uint16_t      pin;
} Key_IO_t;

static const Key_IO_t key_io[KEY_NUM] = {
    { KEY_A_GPIO_Port, KEY_A_Pin },
    { KEY_B_GPIO_Port, KEY_B_Pin },
    { KEY_C_GPIO_Port, KEY_C_Pin },
};

static Key_State_t key_state[KEY_NUM];       /* 每个按键的当前状态 */
static uint32_t    key_press_tick[KEY_NUM];  /* 按下起始时刻 (HAL_GetTick), 用于判定长按 */
static uint8_t     key_last_raw[KEY_NUM];    /* 上一次扫描的原始电平, 用于边沿检测 */

/**
 * @brief  读取按键原始电平 (带越界保护)
 * @retval 0 = 按下 (低电平), 1 = 释放 (高电平); 越界时返回 1
 */
static uint8_t key_read_raw(Key_ID_t key)
{
    if (key >= KEY_NUM) return 1;
    return HAL_GPIO_ReadPin(key_io[key].port, key_io[key].pin);
}

/**
 * @brief  初始化按键状态 (上电后调用一次)
 * @note   所有按键复位为释放态, 原始电平缓存为 1 (高电平)
 */
void Key_Init(void)
{
    for (int i = 0; i < KEY_NUM; i++)
    {
        key_state[i]        = KEY_RELEASE;
        key_press_tick[i]   = 0;
        key_last_raw[i]     = 1;
    }
}

/**
 * @brief  按键扫描 (需在主循环中周期性调用)
 * @note   内部以 KEY_DEBOUNCE_MS 为周期限流, 调用频率高于该值也不会重复扫描;
 *         状态机基于原始电平的边沿 (下降沿按下 / 上升沿释放) 与持续时间判定长按。
 */
void Key_Scan(void)
{
    static uint32_t last_scan_tick = 0;
    uint32_t now = HAL_GetTick();

    /* 消抖: 距上次扫描不足 KEY_DEBOUNCE_MS 则跳过 */
    if (now - last_scan_tick < KEY_DEBOUNCE_MS) return;
    last_scan_tick = now;

    for (int i = 0; i < KEY_NUM; i++)
    {
        uint8_t raw = key_read_raw((Key_ID_t)i);

        if (raw == 0 && key_last_raw[i] == 1)
        {
            /* 下降沿: 刚按下, 记录按下时刻 (后续用于长按计时) */
            key_press_tick[i] = now;
        }
        else if (raw == 1 && key_last_raw[i] == 0)
        {
            /* 上升沿: 刚释放, 无论短按/长按都回到释放态。
             * 注意: 不能只在短按时复位, 否则长按后状态会永久卡在
             * KEY_LONG_PRESS, 导致该按键后续所有操作都无法被识别。 */
            key_state[i] = KEY_RELEASE;
            key_press_tick[i] = 0;
        }
        else if (raw == 0 && key_last_raw[i] == 0)
        {
            /* 持续按住中 */
            if (key_state[i] == KEY_RELEASE)
            {
                /* 首次确认为按下 (消抖通过) */
                key_state[i] = KEY_PRESS;
                key_press_tick[i] = now;
            }
            else if (key_state[i] == KEY_PRESS &&
                     (now - key_press_tick[i]) >= KEY_LONG_PRESS_MS)
            {
                /* 按住时间达到阈值, 升级为长按 */
                key_state[i] = KEY_LONG_PRESS;
            }
        }

        key_last_raw[i] = raw;
    }
}

/**
 * @brief  获取按键当前状态
 * @param  key  按键 ID (KEY_A / KEY_B / KEY_C)
 * @retval 按键状态; 越界时返回 KEY_RELEASE
 */
Key_State_t Key_GetState(Key_ID_t key)
{
    if (key >= KEY_NUM) return KEY_RELEASE;
    return key_state[key];
}

/**
 * @brief  按键是否处于按下态 (短按或长按均算按下)
 * @retval 1 = 按下, 0 = 释放
 */
uint8_t Key_IsPressed(Key_ID_t key)
{
    Key_State_t s = Key_GetState(key);
    return (s == KEY_PRESS || s == KEY_LONG_PRESS) ? 1 : 0;
}
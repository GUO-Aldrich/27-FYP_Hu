#ifndef __KEY_H
#define __KEY_H

#include "main.h"

/* 按键 ID 枚举, KEY_NUM 为按键总数 (用于数组大小 / 循环边界) */
typedef enum {
    KEY_A = 0,
    KEY_B,
    KEY_C,
    KEY_NUM
} Key_ID_t;

/* 按键状态: 释放 / 短按 / 长按 */
typedef enum {
    KEY_RELEASE = 0,
    KEY_PRESS,
    KEY_LONG_PRESS
} Key_State_t;

#define KEY_DEBOUNCE_MS      20     /* 扫描 / 消抖周期 (ms) */
#define KEY_LONG_PRESS_MS    1000   /* 长按判定阈值 (ms) */

/** @brief 初始化按键状态, 上电后调用一次 */
void Key_Init(void);

/** @brief 按键扫描, 需在主循环中周期性调用 (内部自带消抖限流) */
void Key_Scan(void);

/** @brief 获取按键当前状态 (KEY_RELEASE / KEY_PRESS / KEY_LONG_PRESS) */
Key_State_t Key_GetState(Key_ID_t key);

/** @brief 按键是否按下 (短按或长按), 返回 1/0 */
uint8_t Key_IsPressed(Key_ID_t key);

#endif /* __KEY_H */
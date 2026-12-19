/**
 * @file    rtc_bare.h
 * @brief   STM32F1 内置 RTC 的裸寄存器驱动 (不依赖 HAL RTC)
 *
 * 设计说明:
 *   - 直接操作 RTC 寄存器组 (CNTH/CNTL/CRL/PRLH/PRLL), 走 LSE 32.768kHz 外部低速时钟;
 *   - 计数器为 32 位秒计数, 以 2000-01-01 00:00:00 为 epoch 零点;
 *   - 年月日 / 星期 由计数器值软件换算 (Zeller 公式求星期);
 *   - 对外保持 "Bare" 后缀的极简接口, 供 rtc_ui.c / shell 命令 / 其他模块调用.
 *
 * 架构说明 (重要):
 *   - 本模块仅负责 RTC 的【运行期读写】(计数器 <-> 日历).
 *   - RTC 的【初始化】(LSE 使能、预分频 32767、备份域访问、魔数检测与首次默认时间)
 *     由 CubeMX 生成的 Core/Src/rtc.c 中的 MX_RTC_Init() 完成, 在上电时被 main.c 调用一次.
 *   - 因此只要 MX_RTC_Init 已执行, 本模块的接口即可随时使用, 无需重复初始化.
 */
#ifndef __RTC_BARE_H
#define __RTC_BARE_H

#include "main.h"

/** 写入备份寄存器 BKP->DR1 的魔数: 上电时若匹配则说明 RTC 已配置过, 无需重新初始化 */
#define RTC_CONFIGURED_MAGIC   0x32F0

/** epoch 起始年份 (计数器 0 对应的公元年) */
#define RTC_EPOCH_YEAR         2000

/* ---------------- 读: 计数器 -> 时间/日期 ---------------- */

/**
 * @brief  读取当前时分秒
 * @param  h  小时 (0~23) 输出
 * @param  m  分钟 (0~59) 输出
 * @param  s  秒   (0~59) 输出
 * @note   仅读一次计数器; 若需同时取日期避免跨午夜不一致, 请用 rtc_get_datetime_bare().
 */
void rtc_get_time_bare(uint8_t *h, uint8_t *m, uint8_t *s);

/**
 * @brief  读取当前年月日与星期
 * @param  y   年份偏移 (0~99, 即 2000+y) 输出
 * @param  mo  月份 (1~12) 输出
 * @param  d   日   (1~31) 输出
 * @param  w   星期 (0=周日 ... 6=周六) 输出
 * @note   仅读一次计数器; 若需同时取时间避免跨午夜不一致, 请用 rtc_get_datetime_bare().
 */
void rtc_get_date_bare(uint8_t *y, uint8_t *mo, uint8_t *d, uint8_t *w);

/**
 * @brief  【原子】一次性读取年月日星期 + 时分秒
 * @note   只读一次计数器, 保证日期与时间来自同一时刻, 杜绝跨午夜翻转瞬间的不一致.
 *         需要同时显示日期和时间的场合 (如 LCD 时钟、串口打印) 应优先使用本函数.
 */
void rtc_get_datetime_bare(uint8_t *y, uint8_t *mo, uint8_t *d, uint8_t *w,
                           uint8_t *h, uint8_t *m, uint8_t *s);

/* ---------------- 写: 时间/日期 -> 计数器 ---------------- */

/**
 * @brief  设置时分秒 (保留当前日期不变)
 * @param  h  小时 (0~23), 越界自动限幅
 * @param  m  分钟 (0~59), 越界自动限幅
 * @param  s  秒   (0~59), 越界自动限幅
 */
void rtc_set_time_bare(uint8_t h, uint8_t m, uint8_t s);

/**
 * @brief  设置年月日 (保留当前时分秒不变; 星期由日期自动推算, 参数 w 忽略)
 * @param  y   年份偏移 (0~99, 即 2000+y)
 * @param  mo  月份 (1~12)
 * @param  d   日   (1~当月实际天数, 超出自动钳制到月末)
 * @param  w   星期 (保留兼容, 实际不使用)
 */
void rtc_set_date_bare(uint8_t y, uint8_t mo, uint8_t d, uint8_t w);

/**
 * @brief  【原子】一次性设置日期与时间, 只写一次计数器
 * @note   相比分别调用 set_time + set_date, 本函数只读写一次计数器,
 *         避免两次写之间秒计数自增导致的 1 秒偏移. 星期由日期自动推算 (w 忽略).
 */
void rtc_set_datetime_bare(uint8_t y, uint8_t mo, uint8_t d,
                           uint8_t h, uint8_t m, uint8_t s);

#endif /* __RTC_BARE_H */
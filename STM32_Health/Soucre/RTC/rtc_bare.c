/**
 * @file    rtc_bare.c
 * @brief   STM32F1 内置 RTC 裸寄存器驱动实现
 *
 * 硬件背景:
 *   - RTC 时钟域为 LSE (32.768kHz), 与 APB1 异步; 因此访问 RTC 寄存器前必须等 RTOFF 置位,
 *     且读计数器 (CNTH/CNTL) 时若恰逢 LSE 边沿更新, 可能读到高低字节不一致的过渡值 ——
 *     参考手册要求连续读取两次直到一致, 本驱动 rtc_read_counter() 已实现该防护.
 *   - 预分频器默认配置为 32767 (在 Core/Src/rtc.c 的 MX_RTC_Init 完成), 使计数器每 1s 自增 1.
 *   - 计数器为 32 位秒计数, 零点 2000-01-01 00:00:00, 可覆盖到 2136 年, 足够本项目使用.
 */
#include "rtc_bare.h"
#include "stm32f1xx.h"

/* ------------------------------------------------------------------ */
/*  寄存器级原语                                                       */
/* ------------------------------------------------------------------ */

/** 等待 RTC 寄存器可写 (RTOFF=1), 带超时保护, 避免异常情况下死等 */
static void rtc_wait_cnf(void)
{
    volatile uint32_t retry = 0U;
    while (((RTC->CRL & RTC_CRL_RTOFF) == 0U) && (retry < 200000U))
    {
        retry++;
    }
}

/**
 * @brief 安全读取 32 位 RTC 秒计数器
 * @note  CNTH/CNTL 分两次读, LSE 异步更新期间可能读到一半新一半旧的过渡值;
 *        连续读两次, 结果相同才认为有效 (RM0008 18.3.4 节要求).
 *        加重试上限: 极端情况 (如 LSE 停振又持续翻转) 下避免死循环, 超时返回最后一次读值.
 */
static uint32_t rtc_read_counter(void)
{
    uint32_t c1, c2;
    uint32_t retry = 0U;
    do
    {
        c1 = ((uint32_t)(RTC->CNTH & 0xFFFFU) << 16) | (uint32_t)(RTC->CNTL & 0xFFFFU);
        c2 = ((uint32_t)(RTC->CNTH & 0xFFFFU) << 16) | (uint32_t)(RTC->CNTL & 0xFFFFU);
    } while ((c1 != c2) && (++retry < 100000U));
    return c1;
}

/**
 * @brief 写入 32 位 RTC 秒计数器
 * @note  写流程: 进配置模式 (CNF=1) -> 写 CNTL/CNTH -> 退配置模式 (CNF=0) -> 等同步完成
 */
static void rtc_write_counter(uint32_t cnt)
{
    rtc_wait_cnf();
    RTC->CRL |= RTC_CRL_CNF;          /* 进入配置模式, 允许写计数器 */
    rtc_wait_cnf();

    RTC->CNTL = (uint16_t)(cnt & 0xFFFFU);
    RTC->CNTH = (uint16_t)((cnt >> 16) & 0xFFFFU);

    rtc_wait_cnf();
    RTC->CRL &= ~RTC_CRL_CNF;         /* 退出配置模式, 触发把新值加载到 RTC 内核 */
    rtc_wait_cnf();
}

/* ------------------------------------------------------------------ */
/*  日历辅助 (纯软件, 不碰寄存器)                                       */
/* ------------------------------------------------------------------ */

/** 判断是否闰年 (公历规则: 4 年一闰, 百年不闰, 四百年再闰) */
static int rtc_is_leap_year(int y)
{
    return ((y % 4 == 0) && (y % 100 != 0)) || (y % 400 == 0);
}

/** 返回指定年份指定月份的天数 (m: 1~12) */
static int rtc_days_in_month(int y, int m)
{
    static const int days[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int d = days[m];
    if ((m == 2) && rtc_is_leap_year(y)) d++;   /* 闰年 2 月加一天 */
    return d;
}

/**
 * @brief 由公历年月日推算星期 (Zeller 同余公式)
 * @retval 0=周日, 1=周一, ..., 6=周六
 */
static uint8_t rtc_weekday_from_date(int y, int m, int d)
{
    if (m <= 2) { y -= 1; m += 12; }   /* 1/2 月算作上一年的 13/14 月 */
    int k = y % 100;
    int j = y / 100;
    int w = (d + (13 * (m + 1)) / 5 + k + k / 4 + j / 4 + 5 * j) % 7;
    return (uint8_t)((w + 6) % 7);     /* Zeller 原始 0=周六, 平移到 0=周日 */
}

/**
 * @brief 把秒计数器值一次性换算为 年月日星期 + 时分秒
 * @note  集中换算, 供三个 get 接口复用; 单次调用保证日期与时间来自同一计数器值.
 */
static void rtc_decode_counter(uint32_t cnt,
                               uint8_t *y, uint8_t *mo, uint8_t *d, uint8_t *w,
                               uint8_t *h, uint8_t *m, uint8_t *s)
{
    uint32_t total_days = cnt / 86400U;   /* 自 epoch 起整天数 */
    uint32_t secs = cnt % 86400U;         /* 当天秒数 */

    /* 时分秒 */
    *h = (uint8_t)(secs / 3600U);
    *m = (uint8_t)((secs % 3600U) / 60U);
    *s = (uint8_t)(secs % 60U);

    /* 逐年扣除定位年份 */
    uint32_t days = total_days;
    int year = RTC_EPOCH_YEAR;
    while (1)
    {
        int ydays = rtc_is_leap_year(year) ? 366 : 365;
        if (days >= (uint32_t)ydays)
        {
            days -= (uint32_t)ydays;
            year++;
        }
        else break;
    }

    /* 逐月扣除定位月份 */
    int month = 1;
    while (1)
    {
        int mdays = rtc_days_in_month(year, month);
        if (days >= (uint32_t)mdays)
        {
            days -= (uint32_t)mdays;
            month++;
        }
        else break;
    }

    int day = (int)days + 1;   /* days 是当月已过去的天数, +1 得到几号 */

    *y  = (uint8_t)(year - RTC_EPOCH_YEAR);
    *mo = (uint8_t)month;
    *d  = (uint8_t)day;
    *w  = rtc_weekday_from_date(year, month, day);
}

/* ------------------------------------------------------------------ */
/*  对外接口                                                           */
/* ------------------------------------------------------------------ */

void rtc_get_time_bare(uint8_t *h, uint8_t *m, uint8_t *s)
{
    uint8_t y, mo, d, w;
    rtc_decode_counter(rtc_read_counter(), &y, &mo, &d, &w, h, m, s);
}

void rtc_get_date_bare(uint8_t *y, uint8_t *mo, uint8_t *d, uint8_t *w)
{
    uint8_t h, m, s;
    rtc_decode_counter(rtc_read_counter(), y, mo, d, w, &h, &m, &s);
}

void rtc_get_datetime_bare(uint8_t *y, uint8_t *mo, uint8_t *d, uint8_t *w,
                           uint8_t *h, uint8_t *m, uint8_t *s)
{
    /* 只读一次计数器, 日期与时间必然来自同一时刻, 杜绝跨午夜不一致 */
    rtc_decode_counter(rtc_read_counter(), y, mo, d, w, h, m, s);
}

void rtc_set_time_bare(uint8_t h, uint8_t m, uint8_t s)
{
    /* 参数限幅, 防止非法输入写坏计数器 */
    if (h > 23U) h = 23U;
    if (m > 59U) m = 59U;
    if (s > 59U) s = 59U;

    uint32_t days = rtc_read_counter() / 86400U;   /* 保留原日期 */
    rtc_write_counter(days * 86400U
                    + (uint32_t)h * 3600U
                    + (uint32_t)m * 60U
                    + (uint32_t)s);
}

void rtc_set_date_bare(uint8_t y, uint8_t mo, uint8_t d, uint8_t w)
{
    (void)w;   /* 星期由日期自动推算, 此处参数仅为接口兼容 */

    /* 年 / 月限幅 (月必须先确定, 才能计算该月实际天数) */
    if (y > 99U) y = 99U;
    if (mo < 1U) mo = 1U; else if (mo > 12U) mo = 12U;

    int year = RTC_EPOCH_YEAR + (int)y;

    /* 日按当月实际天数钳制: 例如 2 月 30 日 -> 2 月 28/29 日, 而非溢出到 3 月 */
    if (d < 1U) d = 1U;
    int max_day = rtc_days_in_month(year, (int)mo);
    if (d > (uint8_t)max_day) d = (uint8_t)max_day;

    /* 累加从 epoch 到目标年的天数 */
    int days_since_epoch = 0;
    for (int yy = RTC_EPOCH_YEAR; yy < year; yy++)
    {
        days_since_epoch += rtc_is_leap_year(yy) ? 366 : 365;
    }
    /* 累加目标年已过去月份的天数 */
    for (int mm = 1; mm < (int)mo; mm++)
    {
        days_since_epoch += rtc_days_in_month(year, mm);
    }
    days_since_epoch += (int)d - 1;   /* 当月第 1 天已过去了 0 天 */

    uint32_t secs_of_day = rtc_read_counter() % 86400U;   /* 保留原时分秒 */
    rtc_write_counter((uint32_t)days_since_epoch * 86400U + secs_of_day);
}

void rtc_set_datetime_bare(uint8_t y, uint8_t mo, uint8_t d,
                           uint8_t h, uint8_t m, uint8_t s)
{
    /* 全参数限幅 */
    if (y > 99U) y = 99U;
    if (mo < 1U) mo = 1U; else if (mo > 12U) mo = 12U;
    if (h > 23U) h = 23U;
    if (m > 59U) m = 59U;
    if (s > 59U) s = 59U;

    int year = RTC_EPOCH_YEAR + (int)y;

    /* 日按当月实际天数钳制 */
    if (d < 1U) d = 1U;
    int max_day = rtc_days_in_month(year, (int)mo);
    if (d > (uint8_t)max_day) d = (uint8_t)max_day;

    /* 累加从 epoch 到目标日期的天数 */
    int days_since_epoch = 0;
    for (int yy = RTC_EPOCH_YEAR; yy < year; yy++)
    {
        days_since_epoch += rtc_is_leap_year(yy) ? 366 : 365;
    }
    for (int mm = 1; mm < (int)mo; mm++)
    {
        days_since_epoch += rtc_days_in_month(year, mm);
    }
    days_since_epoch += (int)d - 1;

    /* 只写一次计数器: 避免 set_time 与 set_date 分两次写之间秒计数自增造成的 1 秒偏移 */
    rtc_write_counter((uint32_t)days_since_epoch * 86400U
                    + (uint32_t)h * 3600U
                    + (uint32_t)m * 60U
                    + (uint32_t)s);
}
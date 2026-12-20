/**
 * @file fixed_util.h
 * @brief 不依赖 newlib 浮点格式化/strtod 的定点数小工具。
 *
 * 所有函数均为 static inline，只使用整数运算并手动拼装文本，
 * 避免为少量温度/电压/坐标显示把 %f、_dtoa_r、_strtod_l 和双精度软浮点库链入固件。
 */
#ifndef FIXED_UTIL_H
#define FIXED_UTIL_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 由小数位数计算 10^digits；本工程最多使用 4 位小数。 */
static inline uint32_t fx_scale_of(uint8_t decimals)
{
    uint32_t scale = 1U;
    while (decimals > 0U)
    {
        scale *= 10U;
        decimals--;
    }
    return scale;
}

/**
 * @brief 单精度浮点四舍五入到定点整数。
 * @note 输入均为传感器/电压等小范围物理量；额外做了范围钳制以避免 float->int 溢出。
 */
static inline int32_t fx_roundf(float value, uint32_t scale)
{
    float scaled;

    if (value != value)  /* NaN */
    {
        return 0;
    }

    scaled = value * (float)scale;

    if (scaled >= 2147483000.0f)
    {
        return INT32_MAX;
    }
    if (scaled <= -2147483000.0f)
    {
        return INT32_MIN;
    }

    return (int32_t)((scaled >= 0.0f) ? (scaled + 0.5f) : (scaled - 0.5f));
}

/** @brief 定点数拆成符号、整数部分和小数部分绝对值。 */
typedef struct
{
    uint32_t whole;       /**< 整数部分绝对值 */
    uint32_t fraction;    /**< 小数部分绝对值（未做前导零填充） */
    uint8_t  negative;    /**< 是否为负数；-0.x 也会保留负号 */
} fx_parts_t;

static inline fx_parts_t fx_parts(int32_t value, uint32_t scale)
{
    fx_parts_t p;
    uint32_t magnitude;

    p.negative = (value < 0) ? 1U : 0U;

    if (value == INT32_MIN)
    {
        magnitude = (uint32_t)2147483648ULL;
    }
    else
    {
        magnitude = (value < 0) ? (uint32_t)(-value) : (uint32_t)value;
    }

    if (scale == 0U)
    {
        scale = 1U;
    }

    p.whole = magnitude / scale;
    p.fraction = magnitude % scale;
    return p;
}

/**
 * @brief 把定点整数格式化为十进制小数字符串。
 * @param decimals 小数位数，同时决定 scale=10^decimals；最大按 9 位处理。
 * @return 输出字符串所需长度（不含结束符，即使缓冲区不足也返回完整长度）；
 *         buf 为 NULL 或容量为 0 时返回 0。
 */
static inline int fx_format_scaled(char *buf, size_t buf_size,
                                   int32_t scaled, uint8_t decimals)
{
    char whole_digits[10];
    char fraction_digits[9];
    size_t whole_len = 0U;
    size_t needed_len;
    size_t out_len = 0U;
    size_t capacity;
    uint32_t digits_value;
    uint8_t digits;
    fx_parts_t parts;

    if ((buf == NULL) || (buf_size == 0U))
    {
        return 0;
    }

    digits = (decimals > 9U) ? 9U : decimals;
    parts = fx_parts(scaled, fx_scale_of(digits));
    capacity = buf_size - 1U;

    /* 整数部分先按逆序放入临时数组 */
    digits_value = parts.whole;
    do
    {
        whole_digits[whole_len++] = (char)('0' + (digits_value % 10U));
        digits_value /= 10U;
    } while ((digits_value != 0U) && (whole_len < sizeof(whole_digits)));

    needed_len = whole_len + (size_t)((parts.negative != 0U) ? 1U : 0U);
    if (digits != 0U)
    {
        needed_len += (size_t)digits + 1U;
    }

    if ((parts.negative != 0U) && (out_len < capacity))
    {
        buf[out_len++] = '-';
    }

    while ((whole_len > 0U) && (out_len < capacity))
    {
        buf[out_len++] = whole_digits[--whole_len];
    }

    if (digits != 0U)
    {
        int i;

        digits_value = parts.fraction;
        for (i = (int)digits - 1; i >= 0; i--)
        {
            fraction_digits[i] = (char)('0' + (digits_value % 10U));
            digits_value /= 10U;
        }

        if (out_len < capacity)
        {
            buf[out_len++] = '.';
        }

        for (i = 0; i < (int)digits; i++)
        {
            if (out_len >= capacity)
            {
                break;
            }
            buf[out_len++] = fraction_digits[i];
        }
    }

    buf[out_len] = '\0';
    return (int)needed_len;
}

/** @brief 浮点值先放大 scale 倍再格式化。 */
static inline int fx_format_float(char *buf, size_t buf_size,
                                  float value, uint8_t decimals)
{
    uint8_t digits = (decimals > 9U) ? 9U : decimals;
    uint32_t scale = fx_scale_of(digits);

    return fx_format_scaled(buf, buf_size,
                            fx_roundf(value, scale), digits);
}

/**
 * @brief 解析普通十进制文本为定点整数。
 *
 * 支持前导空白、正负号、整数/小数部分；超过 decimals 的第一个小数位用于四舍五入，
 * 后续数字忽略。不支持科学计数法（本工程坐标/传感器 JSON 不使用指数形式）。
 *
 * @param text      输入 C 字符串或 JSON 数值起点
 * @param decimals  目标小数位数
 * @param out       解析结果
 * @return 解析停止位置；无有效数字或结果溢出时返回 NULL。
 */
static inline const char *fx_parse_decimal(const char *text,
                                           uint8_t decimals,
                                           int32_t *out)
{
    const char *p = text;
    uint64_t whole = 0U;
    uint32_t frac = 0U;
    uint32_t scale = fx_scale_of(decimals);
    uint8_t frac_digits = 0U;
    uint8_t round_digit = 0U;
    uint8_t any_digit = 0U;
    uint8_t negative = 0U;

    if (p == NULL || out == NULL)
    {
        return NULL;
    }

    while (*p == ' ' || *p == '\t')
    {
        p++;
    }

    if (*p == '+' || *p == '-')
    {
        negative = (*p == '-') ? 1U : 0U;
        p++;
    }

    while (*p >= '0' && *p <= '9')
    {
        uint32_t digit = (uint32_t)(*p - '0');

        any_digit = 1U;
        if (whole <= (uint64_t)INT32_MAX / 10ULL)
        {
            whole = whole * 10ULL + digit;
        }
        else
        {
            whole = (uint64_t)INT32_MAX + 1ULL;  /* 标记溢出 */
        }
        p++;
    }

    if (*p == '.')
    {
        p++;
        while (*p >= '0' && *p <= '9')
        {
            uint32_t digit = (uint32_t)(*p - '0');

            any_digit = 1U;

            if (frac_digits < decimals)
            {
                frac = frac * 10U + digit;
                frac_digits++;
            }
            else if (frac_digits == decimals)
            {
                round_digit = (uint8_t)digit;
                frac_digits++;
            }
            p++;
        }
    }

    {
        uint64_t max_integer = (negative != 0U)
                               ? ((uint64_t)INT32_MAX + 1ULL)
                               : (uint64_t)INT32_MAX;

        if ((any_digit == 0U) || (whole > max_integer))
        {
            return NULL;
        }
    }

    while (frac_digits < decimals)
    {
        frac *= 10U;
        frac_digits++;
    }

    if (round_digit >= 5U)
    {
        frac++;
        if (frac >= scale)
        {
            frac = 0U;
            whole++;
        }
    }

    {
        uint64_t magnitude = whole * (uint64_t)scale + frac;

        if (negative != 0U)
        {
            if (magnitude > (uint64_t)INT32_MAX + 1ULL)
            {
                return NULL;
            }
            *out = (magnitude == (uint64_t)INT32_MAX + 1ULL)
                   ? INT32_MIN
                   : -(int32_t)magnitude;
        }
        else
        {
            if (magnitude > (uint64_t)INT32_MAX)
            {
                return NULL;
            }
            *out = (int32_t)magnitude;
        }
    }

    return p;
}

#ifdef __cplusplus
}
#endif

#endif /* FIXED_UTIL_H */

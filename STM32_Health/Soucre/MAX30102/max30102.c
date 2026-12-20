/**
 * @file    max30102.c
 * @brief   MAX30102 心率 / 血氧传感器驱动实现 (I2C1 + HAL)
 *
 * 分层:
 *   1. 寄存器读写原语  - max_write_reg / max_read_reg / max_read_buf;
 *   2. 复位与 FIFO     - max_soft_reset / max_fifo_clear;
 *   3. 模式与 LED       - MAX30102_Start / Stop / SetLED / LED_Test;
 *   4. 数据采集         - MAX30102_SampleOnce (从 FIFO 读一组 red+ir);
 *   5. 算法             - MAX30102_Compute (BPM 峰值检测 + SpO2 比值法).
 *
 * 注意: 本模块为独立实现, 与项目其它文件无耦合 (仅依赖 HAL I2C);
 *       保留 MAX30102_* 公开 API 与 MAX30102_Result_t 结构, 以便上层模块直接使用.
 */
#include "max30102.h"
#include <math.h>

#define MAX30102_I2C_TIMEOUT   100U   /* I2C 单次事务超时 (ms) */
#define ALGO_MAX_LEN           200U   /* 与应用层 HR_BUF_LEN 一致: 50Hz 下 4s */
#define ALGO_MAX_PEAKS          24U   /* 200 点、最小峰间距 15 样本时最多约 14 峰, 留余量 */

/* 最近一次 Compute 的诊断量 (供 MAX30102_LastStats 读取, 便于排查无数据原因) */
static uint16_t s_dbg_peaks = 0U;
static float    s_dbg_amp   = 0.0f;
static float    s_dbg_dc_ir = 0.0f;   /* IR 直流分量 (接触/光强) */
static float    s_dbg_pi_ir = 0.0f;   /* 灌注指数 = AC 峰峰值 / DC * 100 (%) */

/* 结果的指数滑动平均 (EMA): 抗瞬时离群值 (如伪峰导致的 176bpm / 噪点导致的 58% SpO2) */
static float s_bpm_ema    = 0.0f;
static float s_spo2_ema   = 0.0f;
static bool  s_ema_inited = false;
/* 读数保持: 记时间戳而不是数窗口数, 避免"保持多久"被调用者的调用频率隐式决定 */
static uint32_t s_last_fresh_tick = 0U;
static bool     s_have_fresh      = false;
static bool     s_held            = false;/* 本次输出是否为保持的旧值 (供上层标注) */

/* FIFO 溢出累计次数 (溢出会破坏数据顺序, 读出超量程垃圾值), 供诊断接口读取 */
static uint32_t s_fifo_ovf_count = 0U;

/* I2C 事务失败累计次数 (含恢复后重试成功的), 供诊断接口读取 */
static uint32_t s_i2c_err_count = 0U;

/* IR 采样滑动平均 (EMA, 系数 1/16): 约 0.3s 收敛, 用于快速判断手指是否接触 */
/* 接触判定状态机: 迟滞 + 连续确认, 避免"碰一下""手从上方掠过"就被当成接触 */
static bool    s_contact      = false;
static uint8_t s_contact_up   = 0U;   /* 连续高于门限的帧数 */
static uint8_t s_contact_down = 0U;   /* 连续低于释放门限的帧数 */

/* 连续打印开关: 默认关闭, 由 shell 命令 max on/off 控制 */
static bool s_print_enabled = false;

/* ========================== I2C 容错 ========================== */

/**
 * @brief  I2C1 总线死锁恢复
 * @note   F103 的 I2C 外设在总线上出现异常 (从机拉住 SDA / 通信被打断) 时会进入 BUSY 卡死,
 *         HAL 的重试无法自愈。流程: 释放外设 -> 用 GPIO 手动打 9 个时钟把从机移出卡住状态
 *         -> 补一个 STOP -> 重新初始化外设。
 *         引脚固定为 I2C1 的 PB6(SCL) / PB7(SDA), 与 i2c.c 中 HAL_I2C_MspInit 一致。
 */
static void max_i2c_bus_recover(void)
{
    GPIO_InitTypeDef gpio = {0};

    HAL_I2C_DeInit(&MAX30102_I2C_HANDLE);

    gpio.Pin   = GPIO_PIN_6 | GPIO_PIN_7;
    gpio.Mode  = GPIO_MODE_OUTPUT_OD;
    gpio.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(GPIOB, &gpio);

    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_7, GPIO_PIN_SET);   /* 先释放 SDA */
    for (uint8_t i = 0U; i < 9U; i++)                    /* 9 个时钟清掉从机残留的移位状态 */
    {
        HAL_GPIO_WritePin(GPIOB, GPIO_PIN_6, GPIO_PIN_RESET);
        HAL_Delay(1);
        HAL_GPIO_WritePin(GPIOB, GPIO_PIN_6, GPIO_PIN_SET);
        HAL_Delay(1);
    }
    /* 手动产生 STOP: SCL 高电平期间 SDA 由低变高 */
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_7, GPIO_PIN_RESET);
    HAL_Delay(1);
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_6, GPIO_PIN_SET);
    HAL_Delay(1);
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_7, GPIO_PIN_SET);
    HAL_Delay(1);

    MX_I2C1_Init();   /* 重新初始化外设, MspInit 会把引脚切回 AF_OD */
}

/* ========================== 寄存器读写原语 ========================== */

/** @brief 写一个寄存器 (失败时恢复总线并重试一次) */
static HAL_StatusTypeDef max_write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    HAL_StatusTypeDef r = HAL_I2C_Master_Transmit(&MAX30102_I2C_HANDLE, MAX30102_ADDR,
                                                  buf, 2, MAX30102_I2C_TIMEOUT);
    if (r != HAL_OK)
    {
        s_i2c_err_count++;
        max_i2c_bus_recover();
        r = HAL_I2C_Master_Transmit(&MAX30102_I2C_HANDLE, MAX30102_ADDR,
                                    buf, 2, MAX30102_I2C_TIMEOUT);
    }
    return r;
}

/** @brief 读一个寄存器 (失败时恢复总线并重试一次) */
static HAL_StatusTypeDef max_read_reg(uint8_t reg, uint8_t *val)
{
    HAL_StatusTypeDef r = HAL_I2C_Mem_Read(&MAX30102_I2C_HANDLE, MAX30102_ADDR, reg,
                                           I2C_MEMADD_SIZE_8BIT, val, 1, MAX30102_I2C_TIMEOUT);
    if (r != HAL_OK)
    {
        s_i2c_err_count++;
        max_i2c_bus_recover();
        r = HAL_I2C_Mem_Read(&MAX30102_I2C_HANDLE, MAX30102_ADDR, reg,
                             I2C_MEMADD_SIZE_8BIT, val, 1, MAX30102_I2C_TIMEOUT);
    }
    return r;
}

/** @brief 从指定寄存器连续读 len 字节 (失败时恢复总线并重试一次) */
static HAL_StatusTypeDef max_read_buf(uint8_t reg, uint8_t *buf, uint16_t len)
{
    HAL_StatusTypeDef r = HAL_I2C_Mem_Read(&MAX30102_I2C_HANDLE, MAX30102_ADDR, reg,
                                           I2C_MEMADD_SIZE_8BIT, buf, len, MAX30102_I2C_TIMEOUT);
    if (r != HAL_OK)
    {
        s_i2c_err_count++;
        max_i2c_bus_recover();
        r = HAL_I2C_Mem_Read(&MAX30102_I2C_HANDLE, MAX30102_ADDR, reg,
                             I2C_MEMADD_SIZE_8BIT, buf, len, MAX30102_I2C_TIMEOUT);
    }
    return r;
}

/* ========================== 复位 / FIFO ========================== */

/**
 * @brief  软复位: 置位 MODE_CONFIG.SR, 等待硬件自动清零 (≤100ms)
 * @retval HAL_OK 复位完成; HAL_TIMEOUT 超时未完成
 */
static HAL_StatusTypeDef max_soft_reset(void)
{
    HAL_StatusTypeDef r = max_write_reg(MAX30102_REG_MODE_CFG, MAX30102_MODE_SR);
    if (r != HAL_OK) return r;

    uint8_t v = MAX30102_MODE_SR;
    uint32_t start = HAL_GetTick();
    while (v & MAX30102_MODE_SR)
    {
        if (max_read_reg(MAX30102_REG_MODE_CFG, &v) != HAL_OK) return HAL_ERROR;
        if (HAL_GetTick() - start > 200U) return HAL_TIMEOUT;
        HAL_Delay(2);
    }
    return HAL_OK;
}

/** @brief 清零 FIFO 写指针 / 溢出计数 / 读指针, 丢弃 FIFO 中残留数据 */
static HAL_StatusTypeDef max_fifo_clear(void)
{
    HAL_StatusTypeDef r = max_write_reg(MAX30102_REG_FIFO_WP, 0);
    if (r != HAL_OK) return r;
    r = max_write_reg(MAX30102_REG_FIFO_OVF, 0);
    if (r != HAL_OK) return r;
    return max_write_reg(MAX30102_REG_FIFO_RP, 0);
}

/** @brief mA -> LED 电流寄存器值 (每 LSB = 0.2mA, 即寄存器值 = mA * 5), 限幅 0~50mA */
static uint8_t max_ma_to_reg(uint8_t ma)
{
    if (ma > 50U) ma = 50U;
    uint16_t v = (uint16_t)ma * 5U;
    if (v > 0xFFU) v = 0xFFU;
    return (uint8_t)v;
}

/* ========================== 初始化 / 识别 ========================== */

HAL_StatusTypeDef MAX30102_ReadID(uint8_t *part_id, uint8_t *rev_id)
{
    if (!part_id || !rev_id) return HAL_ERROR;
    HAL_StatusTypeDef r = max_read_reg(MAX30102_REG_PART_ID, part_id);
    if (r != HAL_OK) return r;
    return max_read_reg(MAX30102_REG_REV_ID, rev_id);
}

HAL_StatusTypeDef MAX30102_Init(void)
{
    HAL_StatusTypeDef r = max_soft_reset();
    if (r != HAL_OK) return r;

    uint8_t part = 0, rev = 0;
    if (MAX30102_ReadID(&part, &rev) != HAL_OK) return HAL_ERROR;
    if (part != MAX30102_PART_ID_VAL) return HAL_ERROR;  /* 非 MAX30102 / 接线错误 */
    (void)rev;
    return HAL_OK;
}

/* ========================== 启停 / 配置 ========================== */

HAL_StatusTypeDef MAX30102_Start(void)
{
    /* 注意: 这里不再做软复位 —— Init 已完成复位和 ID 校验, 重复复位会把之前 SetLED 的
       电流配置静默抹掉, 也让 Start 失败时无法区分是哪一步出错 */
    HAL_StatusTypeDef r = max_fifo_clear();
    if (r != HAL_OK) return r;

    s_contact      = false;   /* 重新开始采样, 接触判定也从头积累 */
    s_contact_up   = 0U;
    s_contact_down = 0U;

    /* FIFO_CONFIG: SMP_AVE=1(无平均, bit[7:5]=000), ROLLOVER_EN=1(bit4), A_FULL=0xF(bit[3:0]) => 0x1F */
    r = max_write_reg(MAX30102_REG_FIFO_CFG, 0x1F);
    if (r != HAL_OK) return r;

    /* SPO2_CONFIG = 0x43: ADC 量程 8192nA / 采样率 50Hz / 18bit (字段含义见 max30102.h) */
    r = max_write_reg(MAX30102_REG_SPO2_CFG, MAX30102_SPO2_CFG_DEFAULT);
    if (r != HAL_OK) return r;

    /* LED1=红光, LED2=红外, 默认电流 */
    r = max_write_reg(MAX30102_REG_LED1_PA, max_ma_to_reg(MAX30102_LED_CURR_MA));
    if (r != HAL_OK) return r;
    r = max_write_reg(MAX30102_REG_LED2_PA, max_ma_to_reg(MAX30102_LED_CURR_MA));
    if (r != HAL_OK) return r;

    /* 进入 SpO2 模式 (bit[2:0]=011), 清除 SHDN/SR 位, 开始采样 */
    return max_write_reg(MAX30102_REG_MODE_CFG, MAX30102_MODE_SPO2);
}

void MAX30102_Stop(void)
{
    uint8_t v = 0;
    /* 先清 FIFO 再掉电: 否则 Stop 期间残留的旧帧会在下次 Start 后被当成新数据读出来 */
    (void)max_fifo_clear();
    s_contact      = false;   /* 停采后不再判定为"有手指接触" */
    s_contact_up   = 0U;
    s_contact_down = 0U;
    if (max_read_reg(MAX30102_REG_MODE_CFG, &v) == HAL_OK)
    {
        max_write_reg(MAX30102_REG_MODE_CFG, v | MAX30102_MODE_SHDN);
    }
}

HAL_StatusTypeDef MAX30102_SetLED(uint8_t ir_ma, uint8_t red_ma)
{
    /* LED1 寄存器对应红光, LED2 对应红外 */
    HAL_StatusTypeDef r = max_write_reg(MAX30102_REG_LED1_PA, max_ma_to_reg(red_ma));
    if (r != HAL_OK) return r;
    return max_write_reg(MAX30102_REG_LED2_PA, max_ma_to_reg(ir_ma));
}

HAL_StatusTypeDef MAX30102_LED_Test(void)
{
    HAL_StatusTypeDef r = MAX30102_Start();
    if (r != HAL_OK) return r;
    return MAX30102_SetLED(50, 50);   /* 两 LED 全亮 50mA */
}

/* ========================== 采样 ========================== */

HAL_StatusTypeDef MAX30102_SampleOnce(uint32_t *ir, uint32_t *red)
{
    if (!ir || !red) return HAL_ERROR;

    /* WP / OVF / RP 三个寄存器地址连续 (0x04~0x06), 一次 burst 读出得到一致快照;
       分三次读的话 WP 可能在两次读之间前进, 指针快照不自洽 */
    uint8_t ptr[3] = { 0 };
    if (max_read_buf(MAX30102_REG_FIFO_WP, ptr, 3) != HAL_OK) return HAL_ERROR;

    uint8_t wp  = ptr[0];
    uint8_t ovf = ptr[1];
    uint8_t rp  = ptr[2];

    /* 溢出说明主循环读取不及时, 丢了一些老样本; 但 FIFO 内 WP..RP 之间的现存数据仍然是
       顺序正确的最新数据 —— 只清除溢出标志继续读, 绝不能清空 FIFO (那会丢掉所有好数据并打乱字节对齐). */
    if (ovf != 0U)
    {
        s_fifo_ovf_count += ovf;
        (void)max_write_reg(MAX30102_REG_FIFO_OVF, 0U);
    }
    if (wp == rp) return HAL_TIMEOUT;   /* FIFO 空, 暂无新数据 */

    /* SpO2 模式每个采样 = 6 字节: [red.2 red.1 red.0] [ir.2 ir.1 ir.0], 18bit MSB first */
    uint8_t buf[6];
    if (max_read_buf(MAX30102_REG_FIFO_DATA, buf, 6) != HAL_OK) return HAL_ERROR;

    uint32_t r = ((uint32_t)buf[0] << 16) | ((uint32_t)buf[1] << 8) | (uint32_t)buf[2];
    uint32_t i = ((uint32_t)buf[3] << 16) | ((uint32_t)buf[4] << 8) | (uint32_t)buf[5];
    r &= 0x3FFFFU;   /* 屏蔽到 18bit */
    i &= 0x3FFFFU;

    /* 合理性校验: LED 常亮时 IR/Red 不可能全 0; 为 0 多半是 I2C 传输错误, 丢弃本帧 */
    if (i == 0U || r == 0U) return HAL_TIMEOUT;

    /* 接触判定: 需要连续 0.3s 高于门限才确认接触 (碰一下不算),
       离开时用更低的门限 + 0.8s 确认 (迟滞), 避免手抖导致接触状态反复翻转 */
    if (!s_contact)
    {
        if ((float)i >= MAX30102_CONTACT_IR_MIN)
        {
            if (++s_contact_up >= MAX30102_CONTACT_CONFIRM)
            {
                s_contact    = true;
                s_contact_up = 0U;
            }
        }
        else
        {
            s_contact_up = 0U;
        }
        s_contact_down = 0U;
    }
    else
    {
        if ((float)i < MAX30102_CONTACT_IR_LOW)
        {
            if (++s_contact_down >= MAX30102_CONTACT_RELEASE)
            {
                s_contact      = false;
                s_contact_down = 0U;
            }
        }
        else
        {
            s_contact_down = 0U;
        }
        s_contact_up = 0U;
    }

    *red = r;
    *ir  = i;
    return HAL_OK;
}

void MAX30102_SetPrintEnabled(bool en)
{
    s_print_enabled = en;
}

bool MAX30102_IsPrintEnabled(void)
{
    return s_print_enabled;
}

bool MAX30102_IsContact(void)
{
    return s_contact;
}

/* ========================== 算法 ========================== */

/* 算法参数 (采样率 50Hz, 每个样本 20ms) */
#define ALGO_BASELINE_WIN    40U    /* 基线滑窗宽度: 40 样本 (0.8s) ≈ 1 个脉搏周期, 保留脉搏(~1Hz) 同时滤除呼吸/按压慢漂移(≤0.5Hz) */
#define ALGO_PEAK_HALF       2U     /* 局部最大值判定的半窗宽度 (±2 点), 避免平滑后平坦漏检 */
#define ALGO_MIN_PEAK_GAP    15U    /* 最小峰间距 (样本) -> 200bpm 上限 (0.3s) */
#define ALGO_MAX_PEAK_GAP    75U    /* 最大峰间距 (样本) -> 40bpm 下限 (1.5s) */
#define ALGO_HOLD_MS         10000U /* 信号短暂丢失时保持上次读数的时长 (ms), 与调用频率无关 */

/**
 * @brief  5 点中值滤波 (in-place): 抑制孤立尖峰/毛刺
 * @note   尖峰会同时抬高峰峰值, 使 "0.3×峰峰值" 的峰值阈值失真 —— 弱脉搏因此被判成"没有峰".
 *         中值滤波对 ~1Hz 的脉搏波形几乎无影响, 只把单点跳变抹掉.
 *         用 5 个 float 的环形缓冲原地处理, 不额外占一个 ALGO_MAX_LEN 的数组.
 */
static void max_median5(float *x, uint16_t n)
{
    if (n < 5U) return;

    float ring[5];
    for (uint16_t k = 0U; k < 5U; k++)
        ring[k] = x[(k < 2U) ? 0U : (uint16_t)(k - 2U)];   /* 起始窗口覆盖索引 -2..2 (越界钳位) */

    for (uint16_t i = 0U; i < n; i++)
    {
        uint16_t ahead = (i + 2U < n) ? (uint16_t)(i + 2U) : (uint16_t)(n - 1U);
        ring[(i + 4U) % 5U] = x[ahead];                   /* 新样本滑入窗口 */

        float w[5] = { ring[0], ring[1], ring[2], ring[3], ring[4] };
        for (uint8_t a = 1U; a < 5U; a++)                 /* 插入排序取中位数 */
        {
            float v = w[a];
            uint8_t b = a;
            while (b > 0U && w[b - 1U] > v) { w[b] = w[b - 1U]; b--; }
            w[b] = v;
        }
        x[i] = w[2];
    }
}

/** @brief 3 点滑动平均 (in-place), 抑制高频噪声, 端点保持原值 */
static void max_smooth(float *x, uint16_t n)
{
    if (n < 3U) return;
    float prev = x[0];
    for (uint16_t i = 1U; i < n - 1U; i++)
    {
        float cur = x[i];
        x[i] = (prev + x[i] + x[i + 1]) / 3.0f;
        prev = cur;
    }
}

/**
 * @brief  滑动均值估计基线并去除: ac[i] = raw[i] - mean(raw[i-half .. i+half])
 * @note   用于消除手指按压变化 / 呼吸引起的慢漂移; 端点窗口自动收缩避免越界
 */
static void max_remove_baseline(const uint32_t *raw, float *ac, uint16_t n)
{
    uint16_t half = ALGO_BASELINE_WIN / 2U;
    for (uint16_t i = 0U; i < n; i++)
    {
        uint16_t lo = (i > half) ? (i - half) : 0U;
        uint16_t hi = (i + half < n) ? (i + half) : (n - 1U);
        uint32_t s = 0U;
        for (uint16_t j = lo; j <= hi; j++) s += raw[j];
        ac[i] = (float)raw[i] - (float)s / (float)(hi - lo + 1U);
    }
}

/** @brief 对 uint16 数组做冒泡升序排序 (样本量小, 简单可靠) */
static void max_sort_u16(uint16_t *a, uint16_t n)
{
    for (uint16_t i = 0; i + 1U < n; i++)
        for (uint16_t j = 0; j + 1U < n - i; j++)
            if (a[j] > a[j + 1U])
            {
                uint16_t t = a[j]; a[j] = a[j + 1U]; a[j + 1U] = t;
            }
}

/**
 * @brief  由一组 red/ir 样本计算 BPM 与 SpO2
 *
 * 处理流程:
 *   1. DC = 整体均值, 过低 (无手指) 直接判无效;
 *   2. 滑窗去基线漂移 → 交流分量 ac_ir / ac_red, 再做 3 点平滑;
 *   3. 幅度检查: ac_ir 的峰峰值过小 (手指未压紧) 判无效;
 *   4. 峰值检测: 固定阈值 (0.3×幅度) + ±2 点窗口局部最大值 + 最小峰间距抑制;
 *   5. BPM: 峰间距经生理范围 [15,75] 样本 (200~40bpm) 过滤后取中位数, 抗异常值;
 *   6. SpO2: 以每个峰为中心取局部窗口, 计算 red/ir 的峰峰值作为 AC,
 *            R = (AC_red/DC_red)/(AC_ir/DC_ir), SpO2 = 110 - 25·R (经验公式, 仅 R∈[0.4,1.6] 内采信).
 */
HAL_StatusTypeDef MAX30102_Compute(uint32_t *ir_buf, uint32_t *red_buf,
                                   uint16_t len, MAX30102_Result_t *result)
{
    if (!ir_buf || !red_buf || !result) return HAL_ERROR;

    result->bpm = 0.0f;
    result->spo2 = 0.0f;
    result->valid = false;
    s_dbg_peaks = 0U; s_dbg_amp = 0.0f;   /* 诊断量先清零, 避免残留上一轮的值 */
    s_dbg_dc_ir = 0.0f; s_dbg_pi_ir = 0.0f;
    bool fresh = false;                   /* 本窗是否算出了新鲜可信的读数 */
    bool finger_lost = false;             /* 手指离开 (DC 过低) 需要复位 EMA 状态 */
    if (len < 30U) goto out;              /* 样本太少 (不足 0.3s), 无法计算 -> 走保持逻辑 */

    uint16_t n = len;
    const uint32_t *pir  = ir_buf;
    const uint32_t *pred = red_buf;
    if (len > ALGO_MAX_LEN)   /* 超长时保留最新的一段 (尾部), 丢掉最老的样本 */
    {
        pir  += (len - ALGO_MAX_LEN);
        pred += (len - ALGO_MAX_LEN);
        n = ALGO_MAX_LEN;
    }

    /* ---- 1. DC 分量 (整体均值) ---- */
    /* 用 float 累加: M3 无 FPU, double 走软件库, 几十~上百周期, 精度需求远低于单精度 */
    float sum_ir = 0.0f, sum_red = 0.0f;
    for (uint16_t i = 0U; i < n; i++)
    {
        sum_ir  += (float)pir[i];
        sum_red += (float)pred[i];
    }
    float inv_n  = 1.0f / (float)n;
    float dc_ir  = sum_ir  * inv_n;
    float dc_red = sum_red * inv_n;
    s_dbg_dc_ir  = dc_ir;   /* 诊断: 直流幅度直接反映手指是否贴好/是否漏光 */

    /* DC 过低 => 无入射光 / 未放手指 -> 复位状态并走保持逻辑 */
    if (dc_ir < 2000.0f || dc_red < 2000.0f)
    {
        finger_lost = true;
        goto out;
    }

    /* ---- 2. 去基线漂移 + 去尖峰 + 平滑 (缓冲放静态区, 避免占栈) ---- */
    static float s_ac_ir[ALGO_MAX_LEN];
    static float s_ac_red[ALGO_MAX_LEN];
    max_remove_baseline(pir,  s_ac_ir,  n);
    max_remove_baseline(pred, s_ac_red, n);
    max_median5(s_ac_ir, n);        /* 先去孤立尖峰, 否则峰峰值被尖峰抬高, 阈值随之失真 */
    max_median5(s_ac_red, n);
    max_smooth(s_ac_ir, n);
    max_smooth(s_ac_red, n);

    /* ---- 3. 脉搏幅度 (峰峰值) 检查 ---- */
    float mx = s_ac_ir[0], mn = s_ac_ir[0];
    for (uint16_t i = 1U; i < n; i++)
    {
        if (s_ac_ir[i] > mx) mx = s_ac_ir[i];
        if (s_ac_ir[i] < mn) mn = s_ac_ir[i];
    }
    float amp_ir = mx - mn;
    s_dbg_amp   = amp_ir;                       /* 诊断: 记录去基线后的处理幅度 */
    s_dbg_pi_ir = amp_ir / dc_ir * 100.0f;      /* 诊断: 灌注指数, 0.3~3% 为正常手指 */
    if (amp_ir < 80.0f) goto out;                        /* 信号太弱, 手指未压紧 / 接触不良 -> 保持 */
    /* 交流超过直流的 20% (PI>20%) 在生理上不可能, 基本都是手指移动/松脱造成的阶跃伪影,
       原阈值 50% 太宽松, 会让整段 4s 窗口被一个伪影作废 (表现为 peaks=0 且 amp 上万) */
    if (amp_ir > 0.2f * dc_ir) goto out;

    /* ---- 4. 峰值检测 (基于 IR 交流分量) ----
       阈值 = 0.3×峰峰值, 以 0 为基准 (去基线后信号围绕 0 波动).
       实测该阈值下心率读数正确 (70~90); 曾尝试改用 min/中线起算, 反而因残余偏置把阈值压低,
       导致重搏波被误判为主峰、BPM 虚高, 故保持此经验值. */
    float thr = 0.3f * amp_ir;
    static uint16_t peaks[ALGO_MAX_PEAKS];
    uint16_t np = 0U;
    for (uint16_t i = ALGO_PEAK_HALF;
         (uint16_t)(i + ALGO_PEAK_HALF) < n && np < ALGO_MAX_PEAKS;
         i++)
    {
        if (s_ac_ir[i] <= thr) continue;
        /* 是否为 [i-HALF, i+HALF] 窗口内最大值 (容忍平滑后的平顶) */
        int is_max = 1;
        for (uint16_t k = i - ALGO_PEAK_HALF; k <= i + ALGO_PEAK_HALF; k++)
        {
            if (k != i && s_ac_ir[k] > s_ac_ir[i]) { is_max = 0; break; }
        }
        if (!is_max) continue;
        if (np > 0U && (i - peaks[np - 1U]) <= ALGO_MIN_PEAK_GAP)
        {
            if (s_ac_ir[i] > s_ac_ir[peaks[np - 1U]]) peaks[np - 1U] = i;   /* 间距过小, 保留较高峰 */
            continue;
        }
        peaks[np++] = i;
    }
    s_dbg_peaks = np;                /* 诊断: 记录检测到的峰数 */

    /* ---- 5. BPM: 峰间距过滤 + 一致性软筛选 (筛不够则中位数保底, 保证能出值) ---- */
    bool have_bpm = false;
    float bpm_raw = 0.0f;
    if (np >= 2U)   /* 至少 2 个峰 (1 个间距) 即可估算心率 */
    {
        static uint16_t gaps[ALGO_MAX_PEAKS - 1U];
        uint16_t ng = 0U;
        for (uint16_t i = 1U; i < np; i++)
        {
            uint16_t g = peaks[i] - peaks[i - 1U];
            if (ng < (ALGO_MAX_PEAKS - 1U) &&
                g >= ALGO_MIN_PEAK_GAP && g <= ALGO_MAX_PEAK_GAP)
            {
                gaps[ng++] = g;
            }
        }
        if (ng >= 1U)
        {
            max_sort_u16(gaps, ng);
            float median = (ng & 1U) ? (float)gaps[ng / 2U]
                                     : 0.5f * ((float)gaps[ng / 2U - 1U] + (float)gaps[ng / 2U]);
            /* 软筛选: 优先采纳中位数 ±25% 内的一致间距 (剔除重搏波/伪峰造成的离群间距);
               筛不出 2 个则退回中位数保底 —— 数据差时也给个值, 瞬时假值由后续 EMA 抗跳变 */
            float keep_sum = 0.0f;
            uint16_t keep_cnt = 0U;
            for (uint16_t i = 0U; i < ng; i++)
            {
                float gf = (float)gaps[i];
                if (gf >= 0.75f * median && gf <= 1.25f * median)
                {
                    keep_sum += gf;
                    keep_cnt++;
                }
            }
            float avg_gap = (keep_cnt >= 2U) ? (keep_sum / (float)keep_cnt) : median;            float bpm = 60.0f * (float)MAX30102_SAMPLE_RATE / avg_gap;
            if (bpm >= 40.0f && bpm <= 200.0f) { bpm_raw = bpm; have_bpm = true; }
        }
    }

    /* ---- 6. SpO2: 以峰为中心取局部窗口, red/ir 峰峰值作为 AC (仅在心率可信时计算) ---- */
    float spo2_raw = 0.0f;
    if (have_bpm && dc_ir > 1.0f && dc_red > 1.0f)
    {
        float ac_ir_sum = 0.0f, ac_red_sum = 0.0f;
        uint16_t cnt = 0U;
        for (uint16_t p = 0U; p < np; p++)
        {
            uint16_t lo = (peaks[p] > 20U) ? (peaks[p] - 20U) : 0U;
            uint16_t hi = (peaks[p] + 20U < n) ? (peaks[p] + 20U) : (n - 1U);
            float imx = s_ac_ir[lo], imn = s_ac_ir[lo];
            float rmx = s_ac_red[lo], rmn = s_ac_red[lo];
            for (uint16_t k = lo; k <= hi; k++)
            {
                if (s_ac_ir[k] > imx) imx = s_ac_ir[k];
                if (s_ac_ir[k] < imn) imn = s_ac_ir[k];
                if (s_ac_red[k] > rmx) rmx = s_ac_red[k];
                if (s_ac_red[k] < rmn) rmn = s_ac_red[k];
            }
            ac_ir_sum  += (imx - imn);
            ac_red_sum += (rmx - rmn);
            cnt++;
        }
        if (cnt > 0U)
        {
            float ac_ir  = ac_ir_sum  / (float)cnt;
            float ac_red = ac_red_sum / (float)cnt;
            if (ac_ir > 1.0f)
            {
                float R = (ac_red / dc_red) / (ac_ir / dc_ir);
                /* 110-25R 只在有效区间近似成立: R∈[0.4,1.6] 对应 SpO2∈[70,100].
                   超出范围是非生理值 (标定缺失/伪峰), 直接判无效给上层显示 n/a,
                   不要 clamp 成 100/50 —— 那会把错值伪装成正常读数 */
                if (R >= 0.4f && R <= 1.6f)
                    spo2_raw = 110.0f - 25.0f * R;
            }
        }
    }

    /* ---- 7. 时间平滑 (EMA) + 离群拒绝: 输出平稳, 抗瞬时伪值 ----
       - 偏差在合理范围内: α=0.4 正常更新;
       - 偏差过大 (疑似伪峰/噪点): 仅 α=0.12 缓慢跟随, 避免直接跳变到假值;
       - 偏差极端 (>±20% SpO2): 直接拒绝, 沿用旧值. */
    if (have_bpm)
    {
        if (!s_ema_inited)
        {
            s_bpm_ema  = bpm_raw;
            s_spo2_ema = (spo2_raw > 0.0f) ? spo2_raw : 0.0f;
            s_ema_inited = true;
        }
        else
        {
            if (s_bpm_ema > 0.0f)
            {
                float r = bpm_raw / s_bpm_ema;
                if (r >= 0.6f && r <= 1.6f)
                    s_bpm_ema = 0.4f * bpm_raw + 0.6f * s_bpm_ema;
                else
                    s_bpm_ema += (bpm_raw - s_bpm_ema) * 0.12f;
            }
            else
            {
                s_bpm_ema = bpm_raw;
            }

            if (spo2_raw > 0.0f && s_spo2_ema > 0.0f)
            {
                float dr = spo2_raw - s_spo2_ema;
                if (dr >= -8.0f && dr <= 8.0f)
                    s_spo2_ema = 0.4f * spo2_raw + 0.6f * s_spo2_ema;
                else if (dr > -20.0f && dr < 20.0f)
                    s_spo2_ema += dr * 0.12f;
                /* 偏差 > ±20%: 拒绝, 沿用旧值 */
            }
            else if (spo2_raw > 0.0f)
            {
                s_spo2_ema = spo2_raw;
            }
        }
    }

    /* 心率可信即输出, 不再要求 SpO2 也有效 (SpO2 缺标定时可能长期无效, 不能因此连心率一起丢掉) */
    fresh = have_bpm;

out:
    if (finger_lost)
    {
        /* 手指离开: 清空 EMA 与保持状态, 否则下一位被测者的读数要从旧值慢慢爬回, 期间显示的是别人的偏置 */
        s_ema_inited = false;
        s_bpm_ema    = 0.0f;
        s_spo2_ema   = 0.0f;
        s_have_fresh = false;
        s_held       = false;
        result->bpm  = 0.0f;
        result->spo2 = 0.0f;
        result->valid = false;
        return HAL_OK;
    }

    /* 连续性保持: 本窗无新鲜读数但近期有可信值时, 沿用上次结果维持连续显示
       (商用脉搏血氧仪的标准行为); 超过 ALGO_HOLD_MS 仍无新鲜值才判无效 (手指真的移开) */
    result->bpm  = s_ema_inited ? s_bpm_ema  : 0.0f;
    result->spo2 = s_ema_inited ? s_spo2_ema : 0.0f;
    if (fresh)
    {
        s_last_fresh_tick = HAL_GetTick();
        s_have_fresh      = true;
        s_held = false;
        result->valid = true;
    }
    else if (s_have_fresh && (HAL_GetTick() - s_last_fresh_tick) < ALGO_HOLD_MS)
    {
        s_held = true;
        result->valid = true;   /* 保持上次读数, 维持连续显示 */
    }
    else
    {
        s_held = false;
        result->valid = false;
    }
    return HAL_OK;
}

/* ========================== 一次性读取 (调试用) ========================== */

/**
 * @brief  连续采集一段样本后调用 Compute, 直接给出结果
 * @note   阻塞式, 采集 300 点 (约 3s) 或等待 5s; 适合 shell 命令快速测试
 */
HAL_StatusTypeDef MAX30102_ReadResult(MAX30102_Result_t *result)
{
    if (!result) return HAL_ERROR;

#define RR_LEN  300U
    static uint32_t ir[RR_LEN];
    static uint32_t red[RR_LEN];

    uint16_t got = 0U;
    uint32_t start = HAL_GetTick();
    while (got < RR_LEN && (HAL_GetTick() - start) < 5000U)
    {
        if (MAX30102_SampleOnce(&ir[got], &red[got]) == HAL_OK)
            got++;
        else
            HAL_Delay(2);
    }
    return MAX30102_Compute(ir, red, got, result);
#undef RR_LEN
}

/* ========================== 诊断 (调试用) ========================== */

void MAX30102_LastStats(uint16_t *peak_count, float *amp_processed)
{
    if (peak_count)    *peak_count    = s_dbg_peaks;
    if (amp_processed) *amp_processed = s_dbg_amp;
}

void MAX30102_LastDc(float *dc_ir, float *pi_ir)
{
    if (dc_ir) *dc_ir = s_dbg_dc_ir;
    if (pi_ir) *pi_ir = s_dbg_pi_ir;
}

uint32_t MAX30102_FifoOverflowCount(void)
{
    return s_fifo_ovf_count;
}

uint32_t MAX30102_I2cErrorCount(void)
{
    return s_i2c_err_count;
}

bool MAX30102_IsHeld(void)
{
    return s_held;
}
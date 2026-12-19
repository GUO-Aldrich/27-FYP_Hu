/**
 * @file    max30102.h
 * @brief   MAX30102 心率 / 血氧传感器驱动接口 (I2C1)
 *
 * 芯片:   MAX30102, 7 位 I2C 从机地址 0x57 (左移一位后 = 0xAE)
 * 接口:   STM32 HAL I2C (hi2c1), PB6=SCL / PB7=SDA, 100kHz
 * 功能:
 *   1. 寄存器读写原语 + 软复位 + FIFO 指针管理;
 *   2. SpO2 模式 (红光 LED1 + 红外 LED2) 配置与启动 / 停止;
 *   3. FIFO 单次采样 (读出一组 red / ir 的 18bit ADC 值);
 *   4. 算法: 由一组 red/ir 采样计算 BPM(心率) 与 SpO2(血氧).
 *
 * 使用流程:
 *   MAX30102_Init() -> MAX30102_Start()
 *   循环: MAX30102_SampleOnce() 采集 N 点 -> MAX30102_Compute() 计算结果
 */
#ifndef __MAX30102_H
#define __MAX30102_H

#include "main.h"
#include "i2c.h"
#include <stdint.h>
#include <stdbool.h>

/* ---------------- 硬件配置 ---------------- */
#define MAX30102_I2C_HANDLE    hi2c1          /* 所使用的 I2C 外设句柄 (CubeMX 生成) */
#define MAX30102_ADDR          (0x57 << 1)   /* 7 位从机地址 0x57 左移 1 位 (HAL 不包含读写位) */

/* ---------------- 寄存器地址 ---------------- */
#define MAX30102_REG_INTR1     0x00   /* 中断状态 1 */
#define MAX30102_REG_INTR2     0x01   /* 中断状态 2 */
#define MAX30102_REG_INTR_EN1  0x02   /* 中断使能 1 */
#define MAX30102_REG_INTR_EN2  0x03   /* 中断使能 2 */
#define MAX30102_REG_FIFO_WP   0x04   /* FIFO 写指针 */
#define MAX30102_REG_FIFO_OVF  0x05   /* FIFO 溢出计数 */
#define MAX30102_REG_FIFO_RP   0x06   /* FIFO 读指针 */
#define MAX30102_REG_FIFO_DATA 0x07   /* FIFO 数据 (每个采样 6 字节: red3 + ir3) */
#define MAX30102_REG_FIFO_CFG  0x08   /* FIFO 配置 (采样平均 / 回卷 / 满阈值) */
#define MAX30102_REG_MODE_CFG  0x09   /* 模式配置 (复位 / 掉电 / 模式) */
#define MAX30102_REG_SPO2_CFG  0x0A   /* SpO2 配置 (ADC 量程 / 采样率 / 脉宽) */
#define MAX30102_REG_LED1_PA   0x0C   /* LED1 (红光) 电流 */
#define MAX30102_REG_LED2_PA   0x0D   /* LED2 (红外) 电流 */
#define MAX30102_REG_MULTI_LED 0x11   /* Multi-LED 时隙控制 1 (0x11/0x12, 仅多模式用到) */
#define MAX30102_REG_REV_ID    0xFE   /* 修订 ID */
#define MAX30102_REG_PART_ID   0xFF   /* 部件 ID, 固定值 0x15 */

/* ---------------- 寄存器位定义 ---------------- */
#define MAX30102_PART_ID_VAL   0x15

#define MAX30102_MODE_SR       (1U << 6)   /* MODE_CONFIG: 软复位 */
#define MAX30102_MODE_SHDN     (1U << 7)   /* MODE_CONFIG: 掉电 */
#define MAX30102_MODE_HR       0x02        /* 模式: 仅红光 (心率) */
#define MAX30102_MODE_SPO2     0x03        /* 模式: 红光 + 红外 (血氧) */

/* SPO2_CONFIG = 0x43 = 0b0100_0011, 按 datasheet 逐字段解码:
     ADC_RGE[7:5] = 010 -> ADC 满量程 8192nA
     SPO2_SR[4:2] = 000 -> 采样率 50Hz
     LED_PW[1:0]  = 11  -> 脉宽 411us, ADC 18bit
   (50Hz 而非 100Hz: FIFO 仅 32 深度, 主循环被温度读取/串口打印阻塞时, 50Hz 有 0.64s 缓冲余量, 不易溢出) */
#define MAX30102_SPO2_CFG_DEFAULT  0x43

/* ---------------- 默认参数 ---------------- */
/* 采样率由 SPO2_CONFIG 的 SPO2_SR 字段直接推导: BPM = 60*fs/间距, fs 必须与寄存器一致,
   手工同步两个常量一旦漏改会让心率整体偏差 (例如 50<->100Hz 直接翻倍), 故不做成可独立配置的常量. */
#define MAX30102_SR_CODE_TO_HZ(c)                                        \
    ((c) == 0U ? 50U   : (c) == 1U ? 100U  : (c) == 2U ? 200U  :         \
     (c) == 3U ? 400U  : (c) == 4U ? 800U  : (c) == 5U ? 1000U :         \
     (c) == 6U ? 1600U : 3200U)
#define MAX30102_SAMPLE_RATE                                             \
    MAX30102_SR_CODE_TO_HZ(((MAX30102_SPO2_CFG_DEFAULT) >> 2) & 0x07U)   /* 当前配置 = 50Hz */
#define MAX30102_LED_CURR_MA   12         /* 默认 LED 电流 (mA), 每 LSB = 0.2mA => 12*5 = 0x3C;
                                             6mA 时 IR 交流峰峰值只有 ~200 LSB, 脉压时常落到噪声里, 12mA 提高信噪比 */
#define MAX30102_CONTACT_IR_MIN   3000.0f  /* IR 高于此值才算"可能接触", 需连续满足才确认 */
#define MAX30102_CONTACT_IR_LOW   1800.0f  /* 迟滞: IR 低于此值才算"可能离开", 避免门限抖动 */
#define MAX30102_CONTACT_CONFIRM  15U      /* 连续 15 帧 (50Hz 下 0.3s) 高于门限才确认接触 */
#define MAX30102_CONTACT_RELEASE  40U      /* 连续 40 帧 (0.8s) 低于释放门限才判定离开 */

/* ---------------- 结果数据结构 ---------------- */
/**
 * @brief 一次计算 (Compute) 输出的结果
 */
typedef struct
{
    float bpm;          /* 心率, 单位 次/分钟; valid=false 时无意义 */
    float spo2;         /* 血氧饱和度, 单位 %; valid=false 或无有效 SpO2 时为 0 */
    bool  valid;        /* 结果是否有效 */
} MAX30102_Result_t;

/* ---------------- API: 初始化 / 识别 ---------------- */
/** @brief 软复位 MAX30102 并校验 PART_ID, 成功返回 HAL_OK */
HAL_StatusTypeDef MAX30102_Init(void);
/** @brief 读取部件 ID (应为 0x15) 与修订 ID */
HAL_StatusTypeDef MAX30102_ReadID(uint8_t *part_id, uint8_t *rev_id);

/* ---------------- API: 启停 / 配置 ---------------- */
/** @brief 配置 SpO2 模式并启动采样 (红光+红外) */
HAL_StatusTypeDef MAX30102_Start(void);
/** @brief 停止采样 (进入掉电模式, 保留寄存器配置) */
void              MAX30102_Stop(void);
/**
 * @brief  设置红光 / 红外 LED 电流
 * @param  ir_ma   红外 LED 电流, 0~50 mA (超出范围自动限幅)
 * @param  red_ma  红光 LED 电流, 0~50 mA
 */
HAL_StatusTypeDef MAX30102_SetLED(uint8_t ir_ma, uint8_t red_ma);
/** @brief 两 LED 全亮 50mA, 自检用 (调用后需自行 MAX30102_Stop 关闭) */
HAL_StatusTypeDef MAX30102_LED_Test(void);

/* ---------------- API: 采样 ---------------- */
/**
 * @brief  从 FIFO 读取一组 (红光, 红外) 采样
 * @param  ir   红外 ADC 值输出 (18bit, 0~262143)
 * @param  red  红光 ADC 值输出
 * @retval HAL_OK 读到新数据; HAL_TIMEOUT 表示 FIFO 暂时为空
 */
HAL_StatusTypeDef MAX30102_SampleOnce(uint32_t *ir, uint32_t *red);

/**
 * @brief  手指是否接触传感器 (带迟滞与连续确认的判定)
 * @retval true   有手指稳定覆盖 (IR 连续 0.3s 高于门限)
 * @note   用于上层决定"是否显示体温/波形"等与人手接触相关的界面元素;
 *         需连续确认, 所以手指快速掠过或碰一下不会触发
 */
bool MAX30102_IsContact(void);

/* ---------------- API: 算法 ---------------- */
/**
 * @brief  由一段 red/ir 采样序列计算 BPM 与 SpO2
 * @param  ir_buf   红外采样缓冲区
 * @param  red_buf  红光采样缓冲区
 * @param  len      采样点数 (建议 >= 50)
 * @param  result   输出结果 (bpm / spo2 / valid)
 * @retval HAL_OK 计算完成 (结果有效性看 result->valid)
 *
 * 算法概要:
 *   - SpO2: 采用 Beer-Lambert 近似, R = (AC_red/DC_red) / (AC_ir/DC_ir),
 *            SpO2 = 110 - 25*R (经典经验公式, 仅作参考量级).
 *   - BPM : 对 IR 信号去直流后做自适应阈值峰值检测, 由峰间距换算.
 */
HAL_StatusTypeDef MAX30102_Compute(uint32_t *ir_buf, uint32_t *red_buf,
                                   uint16_t len, MAX30102_Result_t *result);

/** @brief 采样一次并立即计算结果 (仅用于快速调试) */
HAL_StatusTypeDef MAX30102_ReadResult(MAX30102_Result_t *result);

/* ---------------- API: 连续输出开关 ---------------- */
/**
 * @brief  设置/读取"连续打印测量结果"开关 (驱动本身不打印, 只维护开关)
 * @note   默认关闭, 主循环不再刷串口; 用 shell 命令 `max on` 打开, `max off` 关闭
 */
void MAX30102_SetPrintEnabled(bool en);
bool MAX30102_IsPrintEnabled(void);

/* ---------------- API: 诊断 (调试用) ---------------- */
/**
 * @brief  获取最近一次 Compute 的内部诊断量 (用于排查无数据原因)
 * @param  peak_count     检测到的峰数 (窗口内需 >=2 且间距合法才会输出 BPM)
 * @param  amp_processed  去基线漂移后的 IR 峰峰值 (需 >=80 才认为有脉搏信号)
 * @note   任一参数为 NULL 则跳过
 */
void MAX30102_LastStats(uint16_t *peak_count, float *amp_processed);

/**
 * @brief  获取最近一次 Compute 的直流分量与灌注指数 (判断"手指是否贴好"的关键量)
 * @param  dc_ir   红外直流分量 (环境光 + 反射光的总强度, 参考: 贴好后通常 > 10000)
 * @param  pi_ir   灌注指数 PI = IR 交流峰峰值 / 直流 * 100 (%), 正常手指约 0.3~3%,
 *                 接近 0 说明没压好/漏光/按太紧把血流压没了, >10% 基本是手指移动的伪影
 * @note   任一参数为 NULL 则跳过
 */
void MAX30102_LastDc(float *dc_ir, float *pi_ir);

/**
 * @brief  获取累计 FIFO 溢出次数
 * @note   溢出说明主循环读取不及时, FIFO 内数据顺序被破坏 (会读出超量程的垃圾值).
 *         该值持续增长 => 采集跟不上, 需加快读取或缩短每段处理耗时.
 */
uint32_t MAX30102_FifoOverflowCount(void);

/** @brief 获取累计 I2C 事务失败次数 (含总线恢复后重试成功的), 该值持续增长说明接线/上拉有问题 */
uint32_t MAX30102_I2cErrorCount(void);

/**
 * @brief  本次输出是否为"保持"的旧读数
 * @retval true   信号短暂丢失, 沿用了最近一次的有效读数 (仍标记为 valid, 维持连续显示)
 * @retval false  本次为新鲜算出的读数, 或当前无有效读数 (valid=false)
 */
bool MAX30102_IsHeld(void);

#endif /* __MAX30102_H */
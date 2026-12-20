/**
 * @file    health_sensor.c
 * @brief   MAX30102 心率血氧传感器采样调度实现
 *
 * 从 main.c 拆出的核心采样逻辑块, 额外增加:
 *   - WaveOutCb 回调机制, 让 net_app 注册波形样本接收, 避免模块间直接依赖;
 *   - 所有静态变量封装在本文件内, 外部只能通过公开 API 访问。
 */
#include "health_sensor.h"
#include "app_config.h"
#include "max30102.h"
#include "dash_manager.h"
#include "fixed_util.h"
#include <stdio.h>
#include <string.h>

typedef void (*WaveOutCb_t)(uint32_t ir);

static uint32_t hr_ir[HR_BUF_LEN];
static uint32_t hr_red[HR_BUF_LEN];

static uint16_t hr_cnt = 0U;
static uint32_t hr_window_tick = 0U;
static uint32_t hr_last_sample = 0U;
static uint32_t hr_last_retry = 0U;
static uint8_t  hr_err = 0U;
static bool     max30102_ok = false;
static bool     contact_prev = false;
static WaveOutCb_t wave_out_cb = NULL;

void HealthSensor_SetWaveCb(WaveOutCb_t cb)
{
    wave_out_cb = cb;
}

bool HealthSensor_Init(void)
{
    max30102_ok = (MAX30102_Init() == HAL_OK) && (MAX30102_Start() == HAL_OK);
    if (!max30102_ok)
    {
        printf("[MAX] Init failed: check I2C1 wiring (PB6=SCL/PB7=SDA) & power, retry every 5s\r\n");
    }
    else
    {
        printf("[MAX] MAX30102 ready, %u points (4s) per report\r\n", (unsigned)HR_BUF_LEN);
    }
    hr_cnt = 0U;
    hr_window_tick = 0U;
    hr_err = 0U;
    return max30102_ok;
}

bool HealthSensor_IsOnline(void)
{
    return max30102_ok;
}

bool HealthSensor_IsContact(void)
{
    return max30102_ok && MAX30102_IsContact();
}

static void sensor_retry(uint32_t now)
{
    if ((now - hr_last_retry) < HR_RETRY_MS) return;

    hr_last_retry = now;
    max30102_ok = (MAX30102_Init() == HAL_OK) && (MAX30102_Start() == HAL_OK);

    if (MAX30102_IsPrintEnabled())
        printf("[MAX] retry init: %s\r\n", max30102_ok ? "OK" : "FAILED");

    hr_cnt = 0U;
    hr_err = 0U;
    hr_window_tick = now;
}

static void do_sample(uint32_t now)
{
    uint32_t ir = 0U, red = 0U;
    HAL_StatusTypeDef sr;

    if ((now - hr_last_sample) < HR_SAMPLE_MS) return;
    hr_last_sample = now;

    sr = MAX30102_SampleOnce(&ir, &red);
    if (sr == HAL_OK)
    {
        hr_err = 0U;
        if (hr_cnt == 0U) hr_window_tick = now;

        if (hr_cnt < HR_BUF_LEN)
        {
            hr_ir[hr_cnt]  = ir;
            hr_red[hr_cnt] = red;
            hr_cnt++;
        }

        DashMgr_FeedPpg(ir);

        if (wave_out_cb != NULL)
        {
            wave_out_cb(ir);
        }
    }
    else if (sr == HAL_ERROR)
    {
        if (++hr_err >= 10U)
        {
            if (MAX30102_IsPrintEnabled())
                printf("[MAX] I2C error (%lu total), re-init next cycle\r\n",
                       (unsigned long)MAX30102_I2cErrorCount());
            max30102_ok = false;
            hr_err = 0U;
        }
    }
}

static void settle_window(uint32_t now)
{
    MAX30102_Result_t result = {0};

    if ((hr_cnt < HR_BUF_LEN) && ((now - hr_window_tick) < HR_WINDOW_TIMEOUT))
    {
        return;
    }

    (void)MAX30102_Compute(hr_ir, hr_red, hr_cnt, &result);

    if (MAX30102_IsPrintEnabled())
    {
        if (result.valid)
        {
            fx_parts_t hr = fx_parts(fx_roundf(result.bpm, 10U), 10U);
            fx_parts_t spo2 = fx_parts(fx_roundf(result.spo2, 10U), 10U);

            printf("[MAX] HR %3lu.%lu BPM | SpO2 ",
                   (unsigned long)hr.whole, (unsigned long)hr.fraction);
            if (result.spo2 > 0.0f)
            {
                printf("%2lu.%lu %%",
                       (unsigned long)spo2.whole,
                       (unsigned long)spo2.fraction);
            }
            else
            {
                printf("  n/a");
            }
            if (MAX30102_IsHeld()) printf(" | held");
            printf("\r\n");
        }
        else
        {
            uint16_t peaks = 0U;
            float    amp = 0.0f, dc = 0.0f, pi = 0.0f;
            int32_t  amp_int, dc_int;
            fx_parts_t pi_parts;

            MAX30102_LastStats(&peaks, &amp);
            MAX30102_LastDc(&dc, &pi);

            amp_int = fx_roundf(amp, 1U);
            dc_int = fx_roundf(dc, 1U);
            pi_parts = fx_parts(fx_roundf(pi, 100U), 100U);

            if (dc < 2000.0f)
            {
                printf("[MAX] no finger: dc=%ld samples=%u\r\n",
                       (long)dc_int, (unsigned)hr_cnt);
            }
            else
            {
                printf("[MAX] weak/artifact: peaks=%u amp=%ld dc=%ld PI=%lu.%02lu%% samples=%u\r\n",
                       (unsigned)peaks, (long)amp_int, (long)dc_int,
                       (unsigned long)pi_parts.whole,
                       (unsigned long)pi_parts.fraction,
                       (unsigned)hr_cnt);
            }
        }
    }

    DashMgr_SetVitals(result.valid ? result.bpm : 0.0f,
                      result.valid ? result.spo2 : 0.0f,
                      result.valid);

    hr_cnt = 0U;
    hr_window_tick = now;
}

void HealthSensor_Task(uint32_t now)
{
    bool contact_now;

    contact_now = HealthSensor_IsContact();

    if (contact_now && !contact_prev)
    {
        hr_cnt = 0U;
        hr_window_tick = now;
    }
    contact_prev = contact_now;
    DashMgr_SetContact(contact_now);

    if (!max30102_ok)
    {
        sensor_retry(now);
        return;
    }

    do_sample(now);
    settle_window(now);
}

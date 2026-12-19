/**
 * @file    dash_manager.c
 * @brief   仪表盘数据管理与刷新调度实现
 *
 * 刷新节奏 (全部非阻塞, 由 HAL_GetTick 分频):
 *   - 时钟  : 500ms 检测一次, 串内容不变不刷屏;
 *   - 环境  : 2s 采一次 (AHT20 阻塞约 80ms, FIFO 32 深度可容忍), 顺带采 NTC 体温与电量;
 *   - 波形  : 200ms 刷一次 (5fps), 既跟得上 50Hz 采样, 又把 SPI 占用控制在 ~10ms/帧;
 *   - 体温记录: 10s 记一条, 保留最近 4 分钟, 变化时才重绘趋势.
 */
#include "dash_manager.h"
#include "dashboard.h"
#include "st7789v.h"
#include "rtc_bare.h"
#include "aht20.h"
#include "alarm.h"
#include "esp8266.h"
#include <string.h>

#define DASH_CLOCK_PERIOD_MS   500U     /* 时钟检查周期 */
#define DASH_ENV_PERIOD_MS     2000U    /* 环境温湿度 / 体温 / 电量采样周期 */
#define DASH_WAVE_PERIOD_MS    200U     /* 波形刷新周期 */
#define DASH_REC_PERIOD_MS     10000U   /* 体温记录周期 */

static Dash_SensorData_t data;                            /* 界面数据 */
static Dash_SensorData_t shown;                           /* 上一帧已绘制的数据, 用于变化检测 */

/* 波形缓冲: 存的是 IR 的"交流分量" (ir - 慢速基线), 而不是原始 ADC 值.
   这样固定纵轴量程才成立, 噪声不会被自适应量程放大成假波形.
   一次"扫描"从左往右填满 DASH_WAVE_SAMPLES 点, 填满后清空重新开始 */
static int16_t  wave_buf[DASH_WAVE_SAMPLES];              /* 本次扫描的交流分量 (旧 -> 新) */
static uint16_t wave_cnt;                                 /* 本次扫描已采集点数 */
static bool     wave_dirty;                               /* 有新样本待绘制 */
static bool     wave_restart;                             /* 需要重新开始一次扫描 (清屏) */
static int32_t  wave_fs    = 1500;                        /* 本次扫描的半量程 (LSB), 自适应 */
static int32_t  wave_peak;                                /* 本次扫描内 |交流分量| 的峰值 */
static float    wave_dc;                                  /* 慢速直流基线 */
static bool     wave_dc_inited;

/* 量程自适应参数 */
#define WAVE_FS_MIN      200     /* 量程下限: 太小会把噪声放大成满屏"假波" */
#define WAVE_FS_MAX      8000    /* 量程上限, 防止异常值把波形压成一条线 */
#define WAVE_FS_DEFAULT  1500    /* 首次扫描的默认半量程 */

static float   rec_hist[DASH_REC_POINTS];                 /* 体温记录 (旧 -> 新) */
static uint8_t rec_cnt;

static uint32_t t_clock, t_env, t_wave, t_rec;            /* 各任务上次执行时刻 */

/* ---- 体温显示门槛: 必须"手指接触 + 温度已稳定" 才显示, 且最迟 5s 内必须出来 ---- */
#define BODY_SETTLE_MS        1500U   /* 接触后最短等待时间 (NTC 回温起步) */
#define BODY_STABLE_DELTA_C   0.20f   /* 相邻两次采样温差小于此值视为"不再变化" */
#define BODY_MIN_STABLE_CNT   2U      /* 连续稳定 2 次 (2s 一次 => 约 2s) */
#define BODY_FORCE_SHOW_MS    5000U   /* 接触满 5s 仍未判定稳定时, 也强制显示 (保证响应速度) */

static bool     body_contact;          /* 手指是否接触心率血氧传感器 (由 main 推送) */
static bool     body_sane;             /* NTC 读数本身是否合理 (开路/短路时无效) */
static uint32_t body_contact_tick;     /* 本次接触起始时刻 */
static float    body_last_temp;        /* 上一次参与比较的温度 */
static uint8_t  body_stable_cnt;       /* 连续稳定次数 */

/* ------------------------------------------------------------------ */
/*  内部: 采样                                                          */
/* ------------------------------------------------------------------ */

/**
 * @brief  依据"接触状态 + 温度稳定性"决定体温能否显示
 * @note   未接触 -> 不显示; 接触后要等 NTC 回温并且连续几次几乎不变, 才认为读数可信
 */
static void dash_update_body_valid(void)
{
    if (!body_contact || !body_sane)
    {
        body_stable_cnt = 0;
        body_last_temp  = data.body_temp;
        data.body_valid = false;
        return;
    }

    float d = data.body_temp - body_last_temp;
    if (d < 0.0f) d = -d;
    if (d <= BODY_STABLE_DELTA_C) body_stable_cnt++;
    else                          body_stable_cnt = 0;
    body_last_temp = data.body_temp;

    uint32_t held = HAL_GetTick() - body_contact_tick;

    /* 稳定了就显示; 若一直没稳定, 接触满 5s 也强制显示, 避免用户等太久 */
    data.body_valid = ((body_stable_cnt >= BODY_MIN_STABLE_CNT) && (held >= BODY_SETTLE_MS)) ||
                      (held >= BODY_FORCE_SHOW_MS);
}

/** 由最近一次 ADC_Scan 结果更新电量百分比与充电状态 */
static void dash_update_battery_status(void)
{
    float pct = (Battery_GetVoltage() - 3.2f) * 100.0f;
    if (pct < 0.0f)   pct = 0.0f;
    if (pct > 100.0f) pct = 100.0f;
    data.battery_pct = (uint8_t)pct;

    /* ADC_Scan() 内部已按电压阈值/滞回更新充电状态 */
    data.charging = Battery_IsCharging();
}

/** 采一次环境温湿度 + NTC 体温 + 电池电量 */
static void dash_sample_env(void)
{
    AHT20_Data_t aht;
    if (AHT20_Read(&aht) == HAL_OK && aht.valid)
    {
        data.env_temp = aht.temperature;
        data.humidity = aht.humidity;
    }

    ADC_Scan();
    float bt = NTC_GetTemperature();
    /* NTC 开路/短路时算法返回 ±极限值, 这类读数直接判为不可信 */
    body_sane      = (bt > -10.0f && bt < 60.0f);
    data.body_temp = bt;
    dash_update_body_valid();   /* 是否显示: 还取决于有没有接触、温度稳没稳 */

    dash_update_battery_status();
}

/** 记录一条体温到趋势缓冲, 满 24 条后整体左移 (只剩 96 字节, 开销可忽略) */
static void dash_push_temp_record(void)
{
    if (!data.body_valid) return;

    if (rec_cnt < DASH_REC_POINTS)
    {
        rec_hist[rec_cnt++] = data.body_temp;
    }
    else
    {
        memmove(rec_hist, rec_hist + 1, (DASH_REC_POINTS - 1U) * sizeof(float));
        rec_hist[DASH_REC_POINTS - 1U] = data.body_temp;
    }

    Dashboard_DrawTempTrend(rec_hist, rec_cnt);
}

/* ------------------------------------------------------------------ */
/*  对外接口                                                            */
/* ------------------------------------------------------------------ */

void DashMgr_Init(void)
{
    memset(&data, 0, sizeof(data));
    memset(&shown, 0, sizeof(shown));
    wave_cnt     = 0;
    wave_dirty   = false;
    wave_restart = false;
    wave_fs      = WAVE_FS_DEFAULT;
    wave_peak    = 0;
    rec_cnt      = 0;

    dash_sample_env();         /* 首帧先拿到真实温湿度 / 体温 / 电量 */
    data.wifi_state = ESP_GetWifiState();
    DashMgr_Redraw();          /* 清屏 + 静态框架 + 首帧数值 */

    uint32_t now = HAL_GetTick();
    t_clock = t_env = t_wave = t_rec = now;
}

void DashMgr_Redraw(void)
{
    /* 时钟页运行期间本模块的电量数据不会周期更新; 切回仪表盘时立即补采一次,
       保证电池百分比 / 充电闪电 / WiFi 状态都是当前状态, 而不是离开仪表盘前的旧值 */
    ADC_Scan();
    dash_update_battery_status();
    data.wifi_state = ESP_GetWifiState();

    Dashboard_Init();          /* 清屏 + 静态框架 */

    uint8_t y, mo, d, w, hh, mm, ss;
    rtc_get_datetime_bare(&y, &mo, &d, &w, &hh, &mm, &ss);

    Dashboard_DrawTime(hh, mm, ss);
    Dashboard_DrawDate(y, mo, d);
    Dashboard_DrawVitals(data.bpm, data.spo2, data.sensor_valid);
    Dashboard_DrawBodyTemp(data.body_temp, data.body_valid);
    Dashboard_DrawEnv(data.env_temp, data.humidity);

    /* Dashboard_Init 已复位状态缓存, 这里会强制画出当前 WiFi / 电池状态 */
    Dashboard_DrawWifi(data.wifi_state);
    Dashboard_DrawBattery(data.battery_pct, data.charging);

    if (rec_cnt > 0U) Dashboard_DrawTempTrend(rec_hist, rec_cnt);

    /* 恢复波形: 接触中就把本次扫描已画的部分重画出来, 否则画平直基线 */
    if (body_contact)
    {
        Dashboard_WaveBegin(wave_fs);
        Dashboard_WaveAppend(wave_buf, wave_cnt);
    }
    else
    {
        Dashboard_WaveFlat();
    }

    /* 整页重绘已经反映当前缓冲, 清掉待绘制状态, 避免 Task 再补画同一批点 */
    wave_restart = false;
    wave_dirty   = false;

    shown = data;              /* 已按最新数据重绘, 避免 Task 再重复刷新一遍数值卡 */
}

void DashMgr_FeedPpg(uint32_t ir)
{
    /* 没有接触就不推进波形, 界面保持平直基线 */
    if (!body_contact)
    {
        wave_dc_inited = false;
        return;
    }

    /* 慢速基线 (1/128 系数 @50Hz -> 时间常数约 2.5s): 保留 ~1Hz 的脉搏波形,
       同时把手指压力、环境光等引起的慢漂移减掉, 只留下交流分量 */
    if (!wave_dc_inited)
    {
        wave_dc        = (float)ir;
        wave_dc_inited = true;
    }
    wave_dc += ((float)ir - wave_dc) * (1.0f / 128.0f);

    int32_t ac = (int32_t)ir - (int32_t)wave_dc;
    if (ac >  20000) ac =  20000;    /* 限制在 int16 范围内 */
    if (ac < -20000) ac = -20000;

    int32_t mag = (ac < 0) ? -ac : ac;
    if (mag > wave_peak) wave_peak = mag;

    /* 峰值超出当前量程: 立刻放大并整段重画 —— 保证波峰不会被削平 */
    if (mag > wave_fs)
    {
        wave_fs = mag + mag / 4;
        if (wave_fs > WAVE_FS_MAX) wave_fs = WAVE_FS_MAX;
        wave_restart = true;
    }

    if (wave_cnt >= DASH_WAVE_SAMPLES)
    {
        /* 本次扫描画完: 用本段峰值决定下一次的量程 (留 25% 余量, 有下限防噪声放大),
           这样每个扫描周期量程固定, 波形不会在绘制中途上下伸缩 */
        wave_fs   = wave_peak + wave_peak / 4;
        if (wave_fs < WAVE_FS_MIN) wave_fs = WAVE_FS_MIN;
        if (wave_fs > WAVE_FS_MAX) wave_fs = WAVE_FS_MAX;
        wave_peak = 0;
        wave_cnt  = 0;               /* 已到右边界: 从最左边重新开始 */
        wave_restart = true;
    }

    wave_buf[wave_cnt++] = (int16_t)ac;
    wave_dirty = true;
}

void DashMgr_SetVitals(float bpm, float spo2, bool valid)
{
    data.bpm          = bpm;
    data.spo2         = spo2;
    data.sensor_valid = valid;
}

void DashMgr_SetContact(bool present)
{
    if (present == body_contact) return;

    body_contact = present;
    body_stable_cnt = 0;
    body_last_temp  = data.body_temp;   /* 以接触瞬间的温度为比较起点 */

    /* 接触状态一变, 波形一律从最左边重新开始.
       这里只更新状态, 不直接操作 LCD: 当前可能停留在时钟页,
       直接画波形基线会覆盖时钟; 仪表盘页由 DashMgr_Task 统一刷新,
       从时钟页切回时 DashMgr_Redraw() 会整页恢复. */
    wave_cnt       = 0;
    wave_dirty     = false;
    wave_restart   = true;      /* 下一次绘制重新清屏, 从最左边开始 */
    wave_peak      = 0;
    wave_dc_inited = false;

    if (present)
    {
        body_contact_tick = HAL_GetTick();
    }
    else
    {
        /* 手指离开: 立即隐藏体温, 重新接触要从头判定是否稳定 */
        data.body_valid = false;
    }
}

Dash_SensorData_t *DashMgr_GetData(void)
{
    return &data;
}

void DashMgr_Task(void)
{
    uint32_t now = HAL_GetTick();

    /* ---- 时钟 ---- */
    if ((now - t_clock) >= DASH_CLOCK_PERIOD_MS)
    {
        t_clock = now;

        uint8_t y, mo, d, w, hh, mm, ss;
        rtc_get_datetime_bare(&y, &mo, &d, &w, &hh, &mm, &ss);
        Dashboard_DrawTime(hh, mm, ss);
        Dashboard_DrawDate(y, mo, d);
    }

    /* ---- 环境 / 体温 / 电量: 采样周期到才采, AHT20 读取是阻塞的 ---- */
    if ((now - t_env) >= DASH_ENV_PERIOD_MS)
    {
        t_env = now;
        dash_sample_env();
    }

    /* ---- 体温兜底: 接触满 5s 仍没判定稳定时强制显示, 不等下一个 2s 采样周期 ---- */
    if (body_contact && body_sane && !data.body_valid &&
        (now - body_contact_tick) >= BODY_FORCE_SHOW_MS)
    {
        data.body_valid = true;
    }

    /* WiFi 状态可能由 ESP8266 异步 URC 更新, 不等 2s 环境采样周期 */
    data.wifi_state = ESP_GetWifiState();

    /* ---- 数值卡: 只有数据真的变化才重绘 (memcmp 比反复格式化便宜得多) ---- */
    if (memcmp(&data, &shown, sizeof(data)) != 0)
    {
        shown = data;
        Dashboard_DrawVitals(data.bpm, data.spo2, data.sensor_valid);
        Dashboard_DrawBodyTemp(data.body_temp, data.body_valid);
        Dashboard_DrawEnv(data.env_temp, data.humidity);
        Dashboard_DrawWifi(data.wifi_state);
        Dashboard_DrawBattery(data.battery_pct, data.charging);
    }

    /* ---- 体温记录 ---- */
    if ((now - t_rec) >= DASH_REC_PERIOD_MS)
    {
        t_rec = now;
        dash_push_temp_record();
    }

    /* ---- 波形: 仅在仪表盘页由本任务绘制; 增量补点, 平时不清屏避免闪烁 ---- */
    if ((wave_dirty || wave_restart) && (now - t_wave) >= DASH_WAVE_PERIOD_MS)
    {
        t_wave = now;
        wave_dirty = false;

        if (!body_contact)
        {
            /* 手指离开后的重启请求需要补一条平直中线, 不能只清空绘图区 */
            if (wave_restart)
            {
                wave_restart = false;
                Dashboard_WaveFlat();
            }
        }
        else
        {
            if (wave_restart)
            {
                wave_restart = false;
                Dashboard_WaveBegin(wave_fs);   /* 每次扫描开始/量程变化才清一次屏 */
            }
            Dashboard_WaveAppend(wave_buf, wave_cnt);
        }
    }
}

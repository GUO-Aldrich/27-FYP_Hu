/**
 * @file    esp8266.c
 * @brief   ESP8266 WiFi 模块驱动实现 (USART2 + 环形缓冲 + AT 指令)
 *
 * 分层:
 *   1. 环形缓冲原语  - ISR 入队 / 主循环出队的最小操作集合;
 *   2. 中断回调      - ESP_RxCpltCallback, 由 serial.c 的 HAL_UART_RxCpltCallback 分发;
 *   3. 接收读取      - Available/Read/Flush/Peek/GetResponse;
 *   4. 发送          - esp_write_raw / ESP_Printf;
 *   5. AT 指令封装   - ESP_SendAT / ESP_SendAT_WaitResp / ESP_ExecAndPrint.
 */
#include "esp8266.h"
#include "health_proto.h"
#include "fixed_util.h"
#include "usart.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* ========================== 全局状态 ========================== */

static ESP_RingBuf_t esp_rx;          /**< USART2 接收环形缓冲 */
static uint8_t       esp_rx_byte;     /**< HAL 单字节接收目标 (ISR 与主循环共享) */
static volatile uint32_t esp_rx_dropped = 0U;  /**< 环形缓冲满时丢弃的字节数 */
static volatile uint32_t esp_uart_errors = 0U;  /**< USART2 ORE/FE/NE 等错误次数 */
static volatile uint8_t  esp_rx_reset_request = 0U; /**< UART 错误后请求主循环复位 +IPD 解析状态 */
static volatile uint8_t wifi_state = ESP_WIFI_OFF;
static char urc_line[128];            /**< URC 跨行拼接缓冲 (仅主循环访问) */
static size_t urc_len = 0;
static char sta_ip[20];               /**< 缓存的 STA IP 地址 (esp_net_print_ip 成功时写入) */
static char sta_ssid[ESP_SSID_MAX_LEN + 1U]; /**< 当前 AP 名称 (AT+CWJAP? 或连接命令写入) */
static int  sta_rssi = ESP_RSSI_INVALID;     /**< 当前 AP 信号强度 dBm; 0=尚未获取 */
static int  sta_channel = ESP_CHANNEL_INVALID; /**< 当前 AP 信道号; 0=尚未获取 */

/* ---------------- TCP Server / 客户端链路状态 ---------------- */
#define ESP_TCP_LINK_MAX     5U        /**< ESP8266 多连接 link id 范围 0~4 */

static uint8_t tcp_link_mask = 0;     /**< bit id: 对应 link 已有客户端接入 */
static int8_t  tcp_active_id = -1;    /**< 最近接入、用于推送数据的 link id */
static uint8_t tcp_server_up = 0;     /**< CIPSERVER=1 是否配置成功 */

/* ---------------- TCP 下行数据 (+IPD 负载) 字节缓冲 ---------------- */
#define ESP_TCP_RX_BUF_SIZE  256U

static char     tcp_rx_buf[ESP_TCP_RX_BUF_SIZE];
static uint16_t tcp_rx_head = 0;      /**< 写入位置 (esp_feed_input, 主循环上下文) */
static uint16_t tcp_rx_tail = 0;      /**< 读取位置 (应用层) */

/* +IPD 帧解析: 文本模式下识别 "+IPD,<id>,<len>:" 头, 随后按长度透传 payload */
static uint8_t  ipd_active = 0;
static uint16_t ipd_remain = 0;
static int8_t   ipd_link = -1;

/* ESP_TcpSend / AT 事务事件锁存: 由完整 URC/状态行解析器置位, 事务开始时清零 */
static uint8_t evt_prompt = 0;        /**< 收到 CIPSEND 的 '>' 提示符 */
static uint8_t evt_send_ok = 0;       /**< 收到 SEND OK */
static uint8_t evt_send_fail = 0;     /**< 收到 SEND FAIL / ERROR / 链路关闭 */
static uint8_t evt_at_ok = 0;         /**< 收到独立 OK 状态行 */
static uint8_t evt_at_error = 0;      /**< 收到 ERROR/FAIL/CME ERROR 状态行 */

/* ESP_SendAT_WaitResp 的“仅文本行”响应累积器; +IPD payload 不会进入这里。
   只在一次同步 AT 事务期间由调用方设置, 返回前清空。 */
static char   *at_resp_buf = NULL;
static size_t  at_resp_cap = 0U;
static size_t  at_resp_pos = 0U;

/* ---------------- 外网天气 HTTP 事务 ----------------
   天气请求作为 CIPMUX 客户端连接发出, 使用动态挑选的空闲 link, 并在 URC/+IPD
   分发处与 App 的 TCP Server 数据隔离。响应包含 HTTP 头, 1280B 足够容纳当前
   Open-Meteo 精简字段响应 (实测约 800B 以内, 含响应头)。 */
#define ESP_WX_RX_BUF_SIZE       1280U
#define ESP_WX_REQ_BUF_SIZE      384U
#define ESP_WX_CONNECT_MS        8000U
#define ESP_WX_SEND_MS           5000U
#define ESP_WX_RECV_MS           9000U
#define ESP_WX_CHUNK_MS          50U   /* each wait round yields main loop */
#define ESP_WX_LOC_LEN           16U

/* 默认坐标仅用于接口联调 (深圳一带); 实际位置可用 shell "weather loc" 修改 */
#ifndef ESP_WX_DEFAULT_LAT
#define ESP_WX_DEFAULT_LAT       "22.5431"
#endif
#ifndef ESP_WX_DEFAULT_LON
#define ESP_WX_DEFAULT_LON       "114.0579"
#endif
#ifndef ESP_WX_HOST
#define ESP_WX_HOST              "api.open-meteo.com"
#endif

/* IP 地理定位: 免费接口无需 key, 精简响应体约 70~150B; 仅用于城市级天气坐标。
   移动网络出口 IP 可能把位置定位到运营商出口城市, 因此允许 shell 手动覆盖。 */
#ifndef ESP_WX_LOC_HOST
#define ESP_WX_LOC_HOST          "ip-api.com"
#endif
#ifndef ESP_WX_LOC_PATH
#define ESP_WX_LOC_PATH          "/json/?fields=status,message,lat,lon,query"
#endif
#define ESP_WX_LOC_RECV_MS       7000U

static char     wx_rx_buf[ESP_WX_RX_BUF_SIZE];
static uint16_t wx_rx_len = 0;
static int8_t   wx_link_id = -1;      /**< 当前 HTTP 事务占用的 link; -1=空闲 */
static uint8_t  wx_closed = 0;        /**< 收到该 link 的 CLOSED URC */
static char     wx_lat[ESP_WX_LOC_LEN] = ESP_WX_DEFAULT_LAT;
static char     wx_lon[ESP_WX_LOC_LEN] = ESP_WX_DEFAULT_LON;
static char     wx_loc_ip[16] = "";  /**< IP 定位服务回显的出口 IPv4 */
static uint8_t  wx_loc_source = ESP_WX_LOC_SRC_DEFAULT;
static uint8_t  wx_loc_auto = 1U;     /**< 本次运行允许开机后 IP 自动定位 */
static uint8_t  wx_loc_resolved = 0U; /**< 本次运行已成功完成过 IP 定位 */
static uint32_t wx_wait_chunk_start = 0U; /**< current 50ms chunk start tick */
static uint32_t wx_wait_deadline = 0U;    /**< total recv timeout absolute tick */

/* 一次完整天气更新分为 IP 定位和天气预报两个 HTTP 阶段。wx_http_get() 返回
   BUSY 后会被主循环重复调用，必须记住当前阶段，不能在重入时重新走定位流程，
   否则会用 LOC 的结束标记 "}" 恢复 WX 响应并把天气 JSON 当成坐标解析。 */
typedef enum
{
    WX_PHASE_IDLE = 0,
    WX_PHASE_LOCATE,
    WX_PHASE_FORECAST
} wx_phase_t;

static wx_phase_t wx_phase = WX_PHASE_IDLE;
static const char *wx_active_tag = NULL;    /**< 当前 HTTP 事务日志标签 */
static const char *wx_active_marker = NULL; /**< 当前 HTTP 事务完成标记 */

static ESP_Weather_t weather_cache = {
    ESP_WX_TEMP_INVALID_X10,
    ESP_WX_WIND_INVALID_X10,
    ESP_WX_HUMIDITY_INVALID,
    ESP_WX_CODE_INVALID,
    ESP_WX_STATE_NEVER,
    "--:--",
    0U
};

/* ---------------- 自动联网状态机节拍 ---------------- */
#define ESP_NET_BOOT_WAIT_MS    2000U  /**< 上电后等待模块启动 */
#define ESP_NET_JOIN_RETRY_MS   10000U /**< 一次联网尝试结束后的重试间隔 */
#define ESP_NET_STEP_RETRY_MS   3000U  /**< 查询 IP / 建服失败后的重试间隔 */
#define ESP_NET_INFO_PERIOD_MS  30000U /**< 无 TCP 客户端时刷新 SSID/RSSI 的周期 */
#define ESP_NET_INFO_TIMEOUT_MS 1500U  /**< AT+CWJAP? 单次等待超时 */

/* 外网连通性探测: 连接公共 DNS 的 TCP 53 端口, 不依赖域名解析和 HTTP 网站可用性。
   连续失败到阈值后, 即使 STA 仍关联路由器也进入 SoftAP 配网兜底。 */
#define ESP_NET_INET_INTERVAL_MS    10000U
#define ESP_NET_INET_FAIL_LIMIT      3U
#define ESP_NET_PROBE_TIMEOUT_MS    5000U
#define ESP_NET_PROBE_HOST_A        "223.5.5.5"      /* AliDNS */
#define ESP_NET_PROBE_PORT_A        53U
#define ESP_NET_PROBE_HOST_B        "114.114.114.114" /* 114DNS */
#define ESP_NET_PROBE_PORT_B        53U

#define ESP_WX_FIRST_DELAY_MS   20000U /**< Server 起来后首次天气查询延后, 优先让 App 接入 */
#define ESP_WX_OK_PERIOD_MS     600000U /**< 天气成功后的刷新周期: 10 分钟 */
#define ESP_WX_RETRY_PERIOD_MS  120000U /**< 天气失败后的重试周期: 2 分钟 */

static uint8_t  net_started = 0;
static uint8_t  net_ip_shown = 0;
static uint8_t  net_hint_shown = 0;
static uint8_t  net_join_attempts = 0;
static uint8_t  at_channel_ok = 0U;     /**< 最近一次 AT 探活是否收到模块响应（含 ERROR） */
static uint32_t net_boot_tick = 0;
static uint32_t net_last_join_tick = 0;
static uint32_t net_last_step_tick = 0;
static uint32_t net_last_info_tick = 0; /**< 0=Server 建立后立即查询一次 */
static uint32_t net_last_probe_tick = 0;/**< 0=Server 建立后立即探测外网 */
static uint8_t  net_inet_state = ESP_INET_UNKNOWN;
static uint8_t  net_inet_fail_count = 0U;
static uint32_t net_last_wx_tick = 0;
static uint32_t net_wx_interval_ms = ESP_WX_FIRST_DELAY_MS;

/* ---------------- 首次联网 SNTP 校时状态 ---------------- */
#define ESP_SNTP_RETRY_MS      2000U
#define ESP_SNTP_QUERY_MS      1500U
#define ESP_SNTP_MAX_ATTEMPTS  15U   /* 约 30s，失败后本次上电不再反复占用 AT 通道 */

static uint8_t  sntp_cfg_done = 0U;
static uint8_t  sntp_finished = 0U;
static uint8_t  sntp_attempts = 0U;
static uint32_t sntp_next_tick = 0U;
static uint8_t  sntp_time_ready = 0U;
static ESP_SntpTime_t sntp_time;

#define NET_JOIN_STEP_AT       0U
#define NET_JOIN_STEP_CWMODE   1U
#define NET_JOIN_STEP_REFRESH  2U
#define NET_JOIN_STEP_CWJAP    3U
#define NET_JOIN_STEP_DONE     4U
#define NET_JOIN_STEP_TIMEOUT_MS 4000U  /* AT/CWMODE/CWSTATE 单步超时 */
#define NET_JOIN_CWJAP_TIMEOUT_MS 20000U /* CWJAP 关联+DHCP 可能需要十几秒 */
static uint8_t  net_join_step = NET_JOIN_STEP_AT;

/* ---------------- SoftAP 配网状态 ---------------- */
#define ESP_NET_AP_FALLBACK_ATTEMPTS 2U   /**< 常规联网失败多少轮后开放配网热点 */
#define ESP_PROV_RETRY_MS           15000U /**< 凭据已下发但热点尚未出现时的重试间隔 */
#define ESP_PROV_JOIN_TIMEOUT_MS    20000U /**< CWJAP 未返回终态/URC 时的 JOINING 超时 */
#define ESP_PROV_IP_WAIT_MS          6000U /**< CWJAP 成功后等待 DHCP/CIPSTA IP 的时间 */
#define ESP_PROV_AP_STEP_MS          3000U /**< 建 AP / 建 Server 首次失败后的重试间隔 */
#define ESP_PROV_AP_RETRY_MAX_MS    30000U /**< AT 通道异常时退避后的最大重试间隔 */
#define ESP_PROV_AP_HOLD_MS         30000U /**< STA 成功后保留 AP 供 App 收状态的时间 */
#define ESP_PROV_RESP_BUF_SIZE        320U

/* STM32F103CB 最后一个 1KB Flash 页, 用于掉电保存最近一次配网凭据。
 * 链接脚本已把程序 Flash 长度限制为 127K, 正常代码不会占用此页。 */
#define ESP_CRED_FLASH_ADDR          0x0801FC00UL
#define ESP_CRED_FLASH_PAGE_SIZE     1024U
#define ESP_CRED_MAGIC0              'H'
#define ESP_CRED_MAGIC1              'M'
#define ESP_CRED_MAGIC2              'W'
#define ESP_CRED_MAGIC3              '1'
#define ESP_CRED_VERSION             1U
#define ESP_CRED_HEADER_SIZE         8U  /* magic[4] + ver[2] + len[2] */
#define ESP_CRED_SSID_CAP            32U
#define ESP_CRED_PWD_CAP             63U
#define ESP_CRED_CRC_OFFSET          (ESP_CRED_HEADER_SIZE + \
                                      ESP_CRED_SSID_CAP + \
                                      ESP_CRED_PWD_CAP) /* 103 */
#define ESP_CRED_RECORD_SIZE         106U /* CRC16(2) + 保留(1) 凑半字 */

static char     prov_ssid[ESP_SSID_MAX_LEN + 1U];
static char     prov_password[ESP_PASSWORD_MAX_LEN + 1U];
static uint8_t  prov_has_credentials = 0U;
static uint8_t  prov_request_pending = 0U;
static uint8_t  prov_flash_save_pending = 0U;

static uint8_t  prov_active = 0U;         /**< 配网会话/AP 回退已启用 */
static uint8_t  prov_ap_ready = 0U;       /**< CWMODE=3 + CWSAP 已成功 */
static uint8_t  prov_state = ESP_PROV_IDLE;
static uint8_t  prov_code = ESP_PROV_CODE_OK;
static uint32_t prov_event_id = 0U;        /**< JOINING/成功/失败事件序号 */
static uint32_t prov_last_retry_tick = 0U;
static uint32_t prov_last_ap_step_tick = 0U;
static uint8_t  prov_setup_fail_count = 0U; /**< 建 AP/Server 连续失败次数，用于指数退避 */
static uint32_t prov_join_start_tick = 0U;
static uint32_t prov_connected_tick = 0U;
static uint8_t  prov_ap_shutdown_done = 0U;
static uint8_t  prov_ip_event_pending = 0U; /**< CONNECTED 事件发出时仍无 IP, 拿到 IP 后补一次事件 */

/* ========================== WiFi 状态与异步事件 ========================== */

/** @brief 返回 link mask 中最低位的连接 id; 无连接时为 -1 */
static int8_t esp_first_link_id(void)
{
    uint8_t id;
    for (id = 0; id < ESP_TCP_LINK_MAX; id++)
    {
        if (tcp_link_mask & (uint8_t)(1U << id))
        {
            return (int8_t)id;
        }
    }
    return -1;
}

/** @brief WiFi 掉线/进入连接中时, 清空所有已失效的 TCP 链路、接收缓冲与事务事件 */
static void esp_reset_links(void)
{
    tcp_link_mask = 0;
    tcp_active_id = -1;
    tcp_server_up = 0;

    tcp_rx_head = 0;
    tcp_rx_tail = 0;
    ipd_active = 0;
    ipd_remain = 0;
    ipd_link = -1;

    evt_prompt = 0;
    evt_send_ok = 0;
    evt_send_fail = 0;

    /* 天气事务 link 同样失效; 已解析成功的 weather_cache 保留供 UI 显示 */
    wx_link_id = -1;
    wx_closed = 0;
    wx_rx_len = 0;
    wx_wait_chunk_start = 0U;
    wx_wait_deadline = 0U;
    wx_phase = WX_PHASE_IDLE;
    wx_active_tag = NULL;
    wx_active_marker = NULL;
    if (weather_cache.state == ESP_WX_STATE_BUSY)
    {
        weather_cache.state = ESP_WX_STATE_FAILED;
    }

    /* 注意: 不清 sta_ip/sta_ssid/sta_rssi。本函数也会在重建 TCP Server
       前调用, 网络身份信息仍然有效; WiFi 状态离开 CONNECTED 时由
       ESP_SetWifiState() 显式清除。 */
}

uint8_t ESP_GetWifiState(void)
{
    return wifi_state;
}

void ESP_SetWifiState(uint8_t state)
{
    if (state <= ESP_WIFI_CONNECTED)
    {
        /* 普通 STA 模式下失去连接时, 原有 TCP Server/客户端必然失效。
           SoftAP 配网会话使用 STA+AP 模式: STA 重连期间 AP 侧 TCP 连接和
           CIPSERVER 仍可能存活, 不能清空 link id/server_up, 否则无法把
           WIFI_STATUS 回传给仍连在 HM-SETUP 热点上的手机。 */
        if (state != ESP_WIFI_CONNECTED && prov_active == 0U)
        {
            esp_reset_links();
        }

        if (state != ESP_WIFI_CONNECTED)
        {
            /* IP/RSSI 在失去连接后立即失效; SSID 在 CONNECTING 阶段保留为
               目标热点名, 到达 OFF 后再清空, 避免连接页文本闪烁成 "--"。
               配网模式下即使收到 WIFI DISCONNECT 也保留待连接 SSID。 */
            sta_ip[0] = '\0';
            sta_rssi = ESP_RSSI_INVALID;
            sta_channel = ESP_CHANNEL_INVALID;
            if (state == ESP_WIFI_OFF && prov_active == 0U)
            {
                sta_ssid[0] = '\0';
            }

            /* shell connect 可能在同一个主循环周期内从 CONNECTING 直接走到
               CONNECTED, 未联网分支没有机会把 net_ip_shown 清零。这里必须在
               状态离开 CONNECTED 时主动复位, 否则重连后不会再发 CIPSTA?,
               UI 会一直停留在 0.0.0.0。 */
            net_ip_shown = 0U;
            net_last_info_tick = 0U;
            net_last_step_tick = 0U;
            net_last_probe_tick = 0U;
            net_inet_state = ESP_INET_UNKNOWN;
            net_inet_fail_count = 0U;
        }
        wifi_state = state;
    }
}

int ESP_GetIpAddress(char *out, size_t out_len)
{
    if (out == NULL || out_len == 0U) return 0;

    if (sta_ip[0] == '\0')
    {
        const char *fallback = "0.0.0.0";
        size_t i = 0;
        while (fallback[i] != '\0' && (i + 1U) < out_len)
        {
            out[i] = fallback[i];
            i++;
        }
        out[i] = '\0';
        return (int)i;
    }

    size_t i = 0;
    while (sta_ip[i] != '\0' && (i + 1U) < out_len)
    {
        out[i] = sta_ip[i];
        i++;
    }
    out[i] = '\0';
    return (int)i;
}

int ESP_GetSsid(char *out, size_t out_len)
{
    size_t i = 0;

    if (out == NULL || out_len == 0U)
    {
        return 0;
    }

    while (sta_ssid[i] != '\0' && (i + 1U) < out_len)
    {
        out[i] = sta_ssid[i];
        i++;
    }
    out[i] = '\0';
    return (int)i;
}

int ESP_GetRssi(void)
{
    return sta_rssi;
}

int ESP_GetChannel(void)
{
    return sta_channel;
}

void ESP_SetSsid(const char *ssid)
{
    size_t i = 0;

    if (ssid == NULL)
    {
        sta_ssid[0] = '\0';
        return;
    }

    while (ssid[i] != '\0' && i < ESP_SSID_MAX_LEN)
    {
        sta_ssid[i] = ssid[i];
        i++;
    }
    sta_ssid[i] = '\0';
}

uint16_t ESP_GetTcpPort(void)
{
    return ESP_TCP_PORT;
}

/* ====================== STM32 Flash 凭据掉电存储 ====================== */

/**
 * @brief 从最后一页 Flash 读取最近一次成功接收的 SSID/密码
 * @note  记录格式全部按字节排布, 避免结构体填充/对齐差异:
 *        magic[4] "HMW1" | version(u16 LE) | ssid_len | pwd_len |
 *        ssid[32] | password[63] | crc16(u16 LE) | reserved
 */
static void esp_cred_store_load(void)
{
    const uint8_t *rec = (const uint8_t *)ESP_CRED_FLASH_ADDR;
    uint16_t ssid_len;
    uint16_t pwd_len;
    uint16_t stored_crc;
    uint16_t calc_crc;

    if (rec[0] != (uint8_t)ESP_CRED_MAGIC0 ||
        rec[1] != (uint8_t)ESP_CRED_MAGIC1 ||
        rec[2] != (uint8_t)ESP_CRED_MAGIC2 ||
        rec[3] != (uint8_t)ESP_CRED_MAGIC3 ||
        rec[4] != (uint8_t)(ESP_CRED_VERSION & 0xFFU) ||
        rec[5] != (uint8_t)((ESP_CRED_VERSION >> 8) & 0xFFU))
    {
        return;
    }

    ssid_len = rec[6];
    pwd_len = rec[7];

    if (ssid_len == 0U || ssid_len > ESP_CRED_SSID_CAP ||
        pwd_len > ESP_CRED_PWD_CAP ||
        ((pwd_len != 0U) && (pwd_len < 8U)))
    {
        printf("[NET] Stored WiFi record has invalid length, ignored\r\n");
        return;
    }

    stored_crc = (uint16_t)rec[ESP_CRED_CRC_OFFSET] |
                 ((uint16_t)rec[ESP_CRED_CRC_OFFSET + 1U] << 8);
    calc_crc = HP_Crc16(rec, (uint16_t)ESP_CRED_CRC_OFFSET);

    if (stored_crc != calc_crc)
    {
        printf("[NET] Stored WiFi CRC mismatch, ignored\r\n");
        return;
    }

    (void)memcpy(prov_ssid, &rec[ESP_CRED_HEADER_SIZE], ssid_len);
    prov_ssid[ssid_len] = '\0';

    (void)memcpy(prov_password,
                 &rec[ESP_CRED_HEADER_SIZE + ESP_CRED_SSID_CAP],
                 pwd_len);
    prov_password[pwd_len] = '\0';

    prov_has_credentials = 1U;
    printf("[NET] Loaded WiFi credential from MCU Flash: \"%s\"\r\n",
           prov_ssid);
}

/**
 * @brief 擦除并写入 WiFi 凭据页
 * @retval 1=写入并回读校验成功; 0=Flash 操作失败
 */
static uint8_t esp_cred_store_save(const char *ssid, uint8_t ssid_len,
                                   const char *password, uint8_t pwd_len)
{
    /* static 降低主循环/shell 调用链上的栈峰值; 凭据保存不会并发执行。 */
    static uint8_t rec[ESP_CRED_RECORD_SIZE];
    uint16_t crc;
    uint16_t i;
    HAL_StatusTypeDef hal_status;
    FLASH_EraseInitTypeDef erase_init;
    uint32_t page_error = 0U;
    const uint8_t *flash_ptr = (const uint8_t *)ESP_CRED_FLASH_ADDR;

    if (ssid == NULL || ssid_len == 0U || ssid_len > ESP_CRED_SSID_CAP ||
        password == NULL || pwd_len > ESP_CRED_PWD_CAP)
    {
        return 0U;
    }

    (void)memset(rec, 0, sizeof(rec));

    rec[0] = (uint8_t)ESP_CRED_MAGIC0;
    rec[1] = (uint8_t)ESP_CRED_MAGIC1;
    rec[2] = (uint8_t)ESP_CRED_MAGIC2;
    rec[3] = (uint8_t)ESP_CRED_MAGIC3;
    rec[4] = (uint8_t)(ESP_CRED_VERSION & 0xFFU);
    rec[5] = (uint8_t)((ESP_CRED_VERSION >> 8) & 0xFFU);
    rec[6] = ssid_len;
    rec[7] = pwd_len;

    (void)memcpy(&rec[ESP_CRED_HEADER_SIZE], ssid, ssid_len);
    (void)memcpy(&rec[ESP_CRED_HEADER_SIZE + ESP_CRED_SSID_CAP],
                 password, pwd_len);

    crc = HP_Crc16(rec, (uint16_t)ESP_CRED_CRC_OFFSET);
    rec[ESP_CRED_CRC_OFFSET] = (uint8_t)(crc & 0xFFU);
    rec[ESP_CRED_CRC_OFFSET + 1U] = (uint8_t)((crc >> 8) & 0xFFU);
    rec[ESP_CRED_CRC_OFFSET + 2U] = 0xFFU; /* 保留字节 */

    HAL_FLASH_Unlock();

    (void)memset(&erase_init, 0, sizeof(erase_init));
    erase_init.TypeErase = FLASH_TYPEERASE_PAGES;
    erase_init.Banks = FLASH_BANK_1;
    erase_init.PageAddress = ESP_CRED_FLASH_ADDR;
    erase_init.NbPages = 1U;

    hal_status = HAL_FLASHEx_Erase(&erase_init, &page_error);
    if (hal_status != HAL_OK)
    {
        HAL_FLASH_Lock();
        printf("[NET] WiFi credential page erase failed: %d\r\n",
               (int)hal_status);
        return 0U;
    }

    /* STM32F1 Flash 按 16-bit 半字编程。 */
    for (i = 0U; i < ESP_CRED_RECORD_SIZE; i += 2U)
    {
        uint16_t halfword = (uint16_t)rec[i] | ((uint16_t)rec[i + 1U] << 8);

        hal_status = HAL_FLASH_Program(
            FLASH_TYPEPROGRAM_HALFWORD,
            ESP_CRED_FLASH_ADDR + (uint32_t)i,
            (uint64_t)halfword);

        if (hal_status != HAL_OK)
        {
            HAL_FLASH_Lock();
            printf("[NET] WiFi credential program failed at %u: %d\r\n",
                   (unsigned)i, (int)hal_status);
            return 0U;
        }
    }

    HAL_FLASH_Lock();

    if (memcmp(flash_ptr, rec, sizeof(rec)) != 0)
    {
        printf("[NET] WiFi credential verify failed\r\n");
        return 0U;
    }

    printf("[NET] WiFi credential saved to MCU Flash\r\n");
    return 1U;
}

/* ====================== WiFi 配网凭据与状态接口 ====================== */

static uint8_t esp_wifi_credentials_valid(const uint8_t *ssid, uint8_t ssid_len,
                                          const uint8_t *password, uint8_t password_len)
{
    uint8_t i;

    if (ssid == NULL || ssid_len == 0U || ssid_len > ESP_SSID_MAX_LEN)
    {
        return ESP_PROV_CODE_SSID_INVALID;
    }
    if (password_len > ESP_PASSWORD_MAX_LEN)
    {
        return ESP_PROV_CODE_PASSWORD_BAD;
    }
    if (password_len != 0U && password_len < 8U)
    {
        return ESP_PROV_CODE_PASSWORD_BAD;
    }

    /* 拒绝 CR/LF 等控制字符, 防止通过二进制字段向 AT 通道注入额外命令。
       双引号和反斜杠允许出现, 拼接 AT 字符串时会做转义。 */
    for (i = 0U; i < ssid_len; i++)
    {
        if (ssid[i] < 0x20U || ssid[i] == 0x7FU)
        {
            return ESP_PROV_CODE_SSID_INVALID;
        }
    }
    for (i = 0U; i < password_len; i++)
    {
        if (password[i] < 0x20U || password[i] == 0x7FU)
        {
            return ESP_PROV_CODE_PASSWORD_BAD;
        }
    }

    return ESP_PROV_CODE_OK;
}

static void esp_copy_credential(char *dst, uint8_t max_len,
                                const uint8_t *src, uint8_t src_len)
{
    uint8_t copy_len = (src_len > max_len) ? max_len : src_len;

    if (copy_len > 0U && src != NULL)
    {
        (void)memcpy(dst, src, copy_len);
    }
    dst[copy_len] = '\0';
}

uint8_t ESP_WifiProvisionRequest(const uint8_t *ssid, uint8_t ssid_len,
                                 const uint8_t *password, uint8_t password_len)
{
    uint8_t code = esp_wifi_credentials_valid(ssid, ssid_len, password, password_len);

    if (code != ESP_PROV_CODE_OK)
    {
        return code;
    }

    esp_copy_credential(prov_ssid, ESP_SSID_MAX_LEN, ssid, ssid_len);
    esp_copy_credential(prov_password, ESP_PASSWORD_MAX_LEN, password, password_len);

    prov_has_credentials = 1U;
    prov_request_pending = 1U;
    prov_flash_save_pending = 1U; /* 等 ACK 发出后在网络任务中写 Flash */
    prov_active = 1U;
    prov_code = ESP_PROV_CODE_OK;
    prov_last_retry_tick = 0U;
    prov_connected_tick = 0U;
    prov_join_start_tick = 0U;
    prov_ap_shutdown_done = 0U;
    prov_ip_event_pending = 0U;

    /* 先显示目标 SSID; 真正的 CWJAP 由 ESP_NetTask 在下一轮执行。 */
    ESP_SetSsid(prov_ssid);
    return ESP_PROV_CODE_OK;
}

void ESP_SaveWifiCredential(const char *ssid, const char *password)
{
    size_t ssid_len;
    size_t pwd_len;

    if (ssid == NULL || ssid[0] == '\0')
    {
        return;
    }

    ssid_len = strlen(ssid);
    pwd_len = (password != NULL) ? strlen(password) : 0U;

    if (ssid_len > ESP_SSID_MAX_LEN || pwd_len > ESP_PASSWORD_MAX_LEN)
    {
        return;
    }

    esp_copy_credential(prov_ssid, ESP_SSID_MAX_LEN,
                        (const uint8_t *)ssid, (uint8_t)ssid_len);
    esp_copy_credential(prov_password, ESP_PASSWORD_MAX_LEN,
                        (const uint8_t *)password, (uint8_t)pwd_len);
    prov_has_credentials = 1U;

    /* shell connect 已在主循环上下文执行, 可直接写 Flash; 失败不影响本次连接。 */
    (void)esp_cred_store_save(prov_ssid, (uint8_t)ssid_len,
                              prov_password, (uint8_t)pwd_len);
}

void ESP_EnterProvisioning(void)
{
    prov_active = 1U;
    prov_ap_ready = 0U;
    prov_request_pending = 0U;
    net_join_step = NET_JOIN_STEP_AT;
    prov_last_retry_tick = 0U;
    prov_last_ap_step_tick = 0U;
    prov_setup_fail_count = 0U;
    prov_connected_tick = 0U;
    prov_ap_shutdown_done = 0U;
    prov_ip_event_pending = 0U;

    if (prov_state != ESP_PROV_JOINING)
    {
        prov_state = ESP_PROV_AP_READY;
        prov_code = ESP_PROV_CODE_OK;
    }

    printf("[NET] SoftAP provisioning requested: %s / %s\r\n",
           ESP_PROV_AP_SSID, ESP_PROV_AP_PASSWORD);
}

uint8_t ESP_ProvisionActive(void)
{
    return prov_active;
}

uint8_t ESP_ProvisionIsApReady(void)
{
    return prov_ap_ready;
}

uint8_t ESP_ProvisionGetState(void)
{
    return prov_state;
}

uint8_t ESP_ProvisionGetCode(void)
{
    return prov_code;
}

uint32_t ESP_ProvisionGetEventId(void)
{
    return prov_event_id;
}

const char *ESP_ProvisionGetApSsid(void)
{
    return ESP_PROV_AP_SSID;
}

const char *ESP_ProvisionGetApPassword(void)
{
    return ESP_PROV_AP_PASSWORD;
}

uint8_t ESP_ProvisionGetIpBytes(uint8_t ip[4])
{
    const char *p = sta_ip;
    uint8_t i;

    if (ip == NULL || sta_ip[0] == '\0' || strcmp(sta_ip, "0.0.0.0") == 0)
    {
        return 0U;
    }

    for (i = 0U; i < 4U; i++)
    {
        int value = atoi(p);

        if (value < 0 || value > 255)
        {
            return 0U;
        }
        ip[i] = (uint8_t)value;

        if (i < 3U)
        {
            p = strchr(p, '.');
            if (p == NULL)
            {
                return 0U;
            }
            p++;
        }
    }

    return 1U;
}

/**
 * @brief 识别 "<id>,CONNECT" / "<id>,CLOSED" 形式的 TCP 链路 URC
 * @param event 行尾事件名 ("CONNECT" 或 "CLOSED")
 * @retval 0~4=link id; -1=不匹配
 */
static int esp_parse_link_urc(const char *line, const char *event)
{
    const char *p;
    size_t ev_len;

    if (line[0] < '0' || line[0] > '4' || line[1] != ',')
    {
        return -1;
    }

    p = strstr(line + 2, event);
    if (p == NULL)
    {
        return -1;
    }

    /* URC 独占一行, 事件名后必须是行结束符, 避免误判网络数据载荷 */
    ev_len = strlen(event);
    if (p[ev_len] != '\0')
    {
        return -1;
    }

    return line[0] - '0';
}

/** @brief 该 link 是否为当前外网天气事务占用 */
static uint8_t esp_weather_owns_link(int link_id)
{
    return (wx_link_id >= 0 && link_id == (int)wx_link_id) ? 1U : 0U;
}

/**
 * @brief 把完整文本状态行追加到当前 AT 响应缓冲 (重构出 CRLF 边界)
 * @note  +IPD 数据体在 esp_feed_input() 中被分流, 不会调用本函数, 因此 TCP
 *        负载里的 "OK"/字段名不会污染 WaitResp 的响应缓冲。
 */
static void at_resp_append_line(const char *line)
{
    size_t len;
    size_t room;

    if ((at_resp_buf == NULL) || (at_resp_cap == 0U) ||
        (at_resp_pos >= (at_resp_cap - 1U)))
    {
        return;
    }

    len = strlen(line);
    room = at_resp_cap - 1U - at_resp_pos;
    if (len > room)
    {
        len = room;
    }

    (void)memcpy(at_resp_buf + at_resp_pos, line, len);
    at_resp_pos += len;

    /* 若还有 2 字节容量则保留 CRLF, 否则直接补字符串结束符。 */
    if ((at_resp_cap - 1U - at_resp_pos) >= 2U)
    {
        at_resp_buf[at_resp_pos++] = '\r';
        at_resp_buf[at_resp_pos++] = '\n';
    }

    at_resp_buf[at_resp_pos] = '\0';
}

/** @brief 解析一行 ESP8266 主动上报的 URC */
static void esp_handle_urc_line(const char *line)
{
    int link_id;

    at_resp_append_line(line);

    /* TCP 客户端接入/断开 (如 "0,CONNECT" / "0,CLOSED"), 优先于 WiFi 事件判断 */
    link_id = esp_parse_link_urc(line, "CONNECT");
    if (link_id >= 0)
    {
        if (esp_weather_owns_link(link_id))
        {
            /* 天气 HTTP 连接不是 App 客户端, 不加入 tcp_link_mask/active_id */
            return;
        }

        tcp_link_mask |= (uint8_t)(1U << link_id);
        tcp_active_id = (int8_t)link_id;   /* 总是推送给最近接入的客户端 */
        printf("[NET] App connected (link %d)\r\n", link_id);
        return;
    }

    link_id = esp_parse_link_urc(line, "CLOSED");
    if (link_id >= 0)
    {
        if (esp_weather_owns_link(link_id))
        {
            wx_closed = 1U;
            return;
        }

        tcp_link_mask &= (uint8_t)~(1U << link_id);
        if (tcp_active_id == link_id)
        {
            tcp_active_id = esp_first_link_id();
        }
        printf("[NET] App disconnected (link %d)\r\n", link_id);
        return;
    }

    /* AT/CIPSEND 终止状态均为独立行; 用整行比较可避免 SSID 等字段中包含
       "OK"/"ERROR"/"FAIL" 文本时被误判。payload 已在 +IPD 分支隔离。 */
    if (strcmp(line, "OK") == 0)
    {
        evt_at_ok = 1U;
    }
    else if (strcmp(line, "ERROR") == 0 ||
             strcmp(line, "FAIL") == 0 ||
             strncmp(line, "+CME ERROR:", 11U) == 0 ||
             strncmp(line, "+CMS ERROR:", 11U) == 0)
    {
        evt_at_error = 1U;
        evt_send_fail = 1U;
    }

    if (strcmp(line, "SEND OK") == 0)
    {
        evt_send_ok = 1U;
    }
    else if (strcmp(line, "SEND FAIL") == 0 ||
             strcmp(line, "SEND ERROR") == 0)
    {
        evt_send_fail = 1U;
    }

    /* 注意: 必须先判断 DISCONNECT, 再判断 CONNECTED 相关字符串 */
    if (strstr(line, "WIFI DISCONNECT"))
    {
        ESP_SetWifiState(ESP_WIFI_OFF);
    }
    else if (strstr(line, "WIFI GOT IP") || strstr(line, "+CWSTATE:2"))
    {
        ESP_SetWifiState(ESP_WIFI_CONNECTED);
    }
    else if (strstr(line, "WIFI CONNECTED") || strstr(line, "+CWSTATE:1") ||
             strstr(line, "+CWSTATE:4"))
    {
        /* 已关联 AP, 但在 GOT IP 之前仍显示连接中 */
        if (wifi_state != ESP_WIFI_CONNECTED)
        {
            ESP_SetWifiState(ESP_WIFI_CONNECTING);
        }
    }
}

/** @brief 向 TCP 下行字节缓冲写入一个 payload 字节 (缓冲满时丢弃最新字节) */
static void tcp_rx_push(char c)
{
    uint16_t next = (uint16_t)((tcp_rx_head + 1U) % ESP_TCP_RX_BUF_SIZE);
    if (next == tcp_rx_tail)
    {
        /* 应用层未及时取走; 丢弃该字节以保留已缓存内容的边界 */
        return;
    }
    tcp_rx_buf[tcp_rx_head] = c;
    tcp_rx_head = next;
}

/** @brief 写入天气 HTTP 响应字节; 缓冲满后停止写入但继续按长度消费 +IPD */
static void wx_rx_push(char c)
{
    if ((uint16_t)(wx_rx_len + 1U) < ESP_WX_RX_BUF_SIZE)
    {
        wx_rx_buf[wx_rx_len++] = c;
        wx_rx_buf[wx_rx_len] = '\0';
    }
}

/**
 * @brief 解析 +IPD 头部 (不含结尾冒号)
 * @param header 形如 "+IPD,0,48" (多连接) 或 "+IPD,48" (单连接)
 * @param link_id 输出 link id; 单连接格式时取当前活动链路
 * @param data_len 输出 payload 字节数
 * @retval 0=成功; -1=格式或长度非法
 */
static int esp_parse_ipd_header(const char *header, int *link_id, int *data_len)
{
    int first;
    const char *comma1;
    const char *comma2;

    if (strncmp(header, "+IPD,", 5) != 0)
    {
        return -1;
    }

    first = atoi(header + 5);
    comma1 = strchr(header + 5, ',');
    if (comma1 == NULL)
    {
        /* 单连接格式: +IPD,<len> */
        *link_id = (tcp_active_id >= 0) ? (int)tcp_active_id : 0;
        *data_len = first;
        return (*data_len > 0) ? 0 : -1;
    }

    /* 多连接格式: +IPD,<id>,<len> */
    comma2 = strchr(comma1 + 1, ',');
    if (comma2 != NULL)
    {
        *link_id = first;
        *data_len = atoi(comma2 + 1);
    }
    else
    {
        /* 某些固件版本可能为 +IPD,<len>,<id>; 本工程固定 CIPMUX=1,
           标准顺序是 id,len, 这里按 id,len 解析即可。 */
        *link_id = first;
        *data_len = atoi(comma1 + 1);
    }

    if (*link_id < 0 || *link_id >= (int)ESP_TCP_LINK_MAX || *data_len <= 0)
    {
        return -1;
    }
    return 0;
}

/**
 * @brief 把任意长度的接收块送入解析器:
 *        文本部分按 \\r\\n 拆行做 URC/AT 事件识别; +IPD 后按声明长度透传 TCP 数据。
 *        AT 响应与异步 URC、ESP_TcpSend 等待循环共用此入口。
 */
static void esp_feed_input(const char *data, int len)
{
    int i;

    /* UART 硬件错误通常意味着已经丢字节, 继续按旧的 +IPD 长度消费会把后续
       OK/URC 当成 payload。所有解析状态只在主循环上下文的本函数内复位。 */
    if (esp_rx_reset_request != 0U)
    {
        esp_rx_reset_request = 0U;
        urc_len = 0U;
        ipd_active = 0U;
        ipd_remain = 0U;
        ipd_link = -1;
    }

    for (i = 0; i < len; i++)
    {
        char c = data[i];

        /* -------- +IPD 数据体: 不做行拆分/关键字匹配, 按 link 分流 -------- */
        if (ipd_active)
        {
            if (esp_weather_owns_link((int)ipd_link))
            {
                wx_rx_push(c);
            }
            else
            {
                tcp_rx_push(c);
            }

            if (ipd_remain > 0U)
            {
                ipd_remain--;
            }
            if (ipd_remain == 0U)
            {
                ipd_active = 0U;
                ipd_link = -1;
            }
            continue;
        }

        /* CIPSEND 的 '>' 提示符没有行结束符; ATE0 已关回显, 文本模式下出现的
           '>' 只可能是提示符 (TCP payload 已在上面的 IPD 分支隔离)。 */
        if (c == '>')
        {
            evt_prompt = 1U;
            urc_len = 0;
            continue;
        }

        /* +IPD 头结束冒号: urc_line 此时为 "+IPD,<id>,<len>" */
        if (c == ':' && urc_len >= 5U &&
            strncmp(urc_line, "+IPD,", 5) == 0)
        {
            int link_id = 0;
            int data_len = 0;

            urc_line[urc_len] = '\0';
            if (esp_parse_ipd_header(urc_line, &link_id, &data_len) == 0)
            {
                ipd_active = 1U;
                ipd_remain = (uint16_t)data_len;
                ipd_link = (int8_t)link_id;

                /* App 数据来自哪个客户端, 后续就把它作为回复目标;
                   天气 link 的 HTTP 数据不能覆盖当前 App link。 */
                if (!esp_weather_owns_link(link_id))
                {
                    tcp_active_id = (int8_t)link_id;
                }
            }
            urc_len = 0;
            continue;   /* 冒号本身不进入行缓冲 */
        }

        if (c == '\n' || c == '\r')
        {
            if (urc_len > 0)
            {
                urc_line[urc_len] = '\0';
                esp_handle_urc_line(urc_line);
                urc_len = 0;
            }
        }
        else if (urc_len + 1U < sizeof(urc_line))
        {
            urc_line[urc_len++] = c;
        }
        else
        {
            /* 行过长: 丢弃当前未完成行, 重新同步到下一个换行 */
            urc_len = 0;
        }
    }
}

void ESP_PollEvents(void)
{
    char chunk[128];
    int n;

    while ((n = ESP_RX_Read(chunk, sizeof(chunk) - 1)) > 0)
    {
        esp_feed_input(chunk, n);
    }
}

/**
 * @brief AT 事务开始前排空并解析已到达数据，但不丢弃 +IPD 负载状态。
 * @note  旧实现直接 ESP_RX_Flush(), 若此时 App 的半个 +IPD 帧已到达, 会把
 *        剩余 payload 当成 URC 文本。这里先完整喂给解析器, 再清事件锁存。
 */
static void esp_at_prepare(void)
{
    ESP_PollEvents();

    /* 非 IPD 状态下丢弃上一条未结束的文本行; IPD 头解析完成时 urc_len 本应为 0。 */
    if (ipd_active == 0U)
    {
        urc_len = 0U;
    }

    evt_prompt = 0U;
    evt_send_ok = 0U;
    evt_send_fail = 0U;
    evt_at_ok = 0U;
    evt_at_error = 0U;
}

HAL_StatusTypeDef ESP_RefreshWifiState(uint32_t timeout_ms)
{
    char resp[160];

    HAL_StatusTypeDef ret =
        ESP_SendAT_WaitResp("AT+CWSTATE?", "OK", resp, sizeof(resp), timeout_ms);

    if (ret != HAL_OK)
    {
        return ret;
    }

    const char *marker = strstr(resp, "+CWSTATE:");
    if (marker == NULL)
    {
        return HAL_ERROR;
    }

    const char *colon = strchr(marker, ':');
    if (colon == NULL)
    {
        return HAL_ERROR;
    }

    int state = atoi(colon + 1);
    if (state == 2)
    {
        ESP_SetWifiState(ESP_WIFI_CONNECTED);
    }
    else if (state == 1 || state == 4)
    {
        ESP_SetWifiState(ESP_WIFI_CONNECTING);
    }
    else if (state == 0 || state == 3)
    {
        ESP_SetWifiState(ESP_WIFI_OFF);
    }

    return HAL_OK;
}

/* ========================== 环形缓冲原语 ========================== */

/** @brief 当前可读字节数 (利用无符号回绕天然处理 head<tail) */
static inline int esp_rx_available(void)
{
    int ret = (int)(esp_rx.head - esp_rx.tail);
    if (ret < 0) ret += ESP_RX_BUF_SIZE;
    return ret;
}

/**
 * @brief 入队一个字节 (ISR 调用)
 * @note 保留 1 个空槽区分空/满; 缓冲满时丢弃最新字节并计数。不能在 ISR 中
 *       推进 tail, 否则会与主循环单消费者的 tail 更新形成竞争。
 */
static inline void esp_rx_push(uint8_t b)
{
    uint16_t next_head =
        (uint16_t)((esp_rx.head + 1U) % ESP_RX_BUF_SIZE);

    if (next_head == esp_rx.tail)
    {
        esp_rx_dropped++;
        return;
    }

    esp_rx.buf[esp_rx.head] = b;
    esp_rx.head = next_head;
}

/** @brief 出队一个字节 (主循环调用, 调用前需保证 available>0) */
static inline uint8_t esp_rx_pop(void)
{
    uint8_t b = esp_rx.buf[esp_rx.tail];
    esp_rx.tail = (esp_rx.tail + 1) % ESP_RX_BUF_SIZE;
    return b;
}

/* ========================== 初始化 / 中断回调 ========================== */

/**
 * @brief  ESP8266 驱动初始化: 清零环形缓冲并启动 USART2 单字节接收中断
 * @note   必须在串口初始化完成后调用; 之后每个字节到达都会触发 ESP_RxCpltCallback
 */
void ESP_Init(void)
{
    /* 先恢复上次配网凭据; 后续 esp_net_join() 会主动 AT+CWJAP 回连。 */
    esp_cred_store_load();

    esp_rx.head = 0;
    esp_rx.tail = 0;
    urc_len = 0U;
    at_channel_ok = 0U;
    prov_setup_fail_count = 0U;
    esp_rx_reset_request = 0U;
    at_resp_buf = NULL;
    at_resp_cap = 0U;
    at_resp_pos = 0U;

    tcp_rx_head = 0U;
    tcp_rx_tail = 0U;
    ipd_active = 0U;
    ipd_remain = 0U;
    ipd_link = -1;

    evt_prompt = 0U;
    evt_send_ok = 0U;
    evt_send_fail = 0U;
    evt_at_ok = 0U;
    evt_at_error = 0U;

    wx_link_id = -1;
    wx_closed = 0U;
    wx_rx_len = 0U;
    wx_rx_buf[0] = '\0';
    wx_phase = WX_PHASE_IDLE;
    wx_active_tag = NULL;
    wx_active_marker = NULL;

    sta_ip[0] = '\0';
    sta_ssid[0] = '\0';
    sta_rssi = ESP_RSSI_INVALID;
    sta_channel = ESP_CHANNEL_INVALID;

    HAL_UART_Receive_IT(&huart2, &esp_rx_byte, 1);
}

/**
 * @brief  USART2 接收完成回调 (在 serial.c 的 HAL_UART_RxCpltCallback 中被分发调用)
 * @note   把刚收到的字节入队, 立即重新武装下一次单字节接收, 实现连续不间断接收
 */
void ESP_RxCpltCallback(void)
{
    esp_rx_push(esp_rx_byte);
    HAL_UART_Receive_IT(&huart2, &esp_rx_byte, 1);
}

/**
 * @brief  USART2 错误恢复 (由 serial.c 的 HAL_UART_ErrorCallback 分发)
 * @note   只在 ISR 中清标志、计数并重新武装接收; +IPD/URC 解析状态交给
 *         esp_feed_input() 在主循环上下文复位。
 */
void ESP_UartErrorCallback(void)
{
    esp_uart_errors++;
    esp_rx_reset_request = 1U;

    __HAL_UART_CLEAR_OREFLAG(&huart2);
    __HAL_UART_CLEAR_NEFLAG(&huart2);
    __HAL_UART_CLEAR_FEFLAG(&huart2);

    (void)HAL_UART_Receive_IT(&huart2, &esp_rx_byte, 1);
}

uint32_t ESP_GetRxDropCount(void)
{
    return esp_rx_dropped;
}

uint32_t ESP_GetUartErrorCount(void)
{
    return esp_uart_errors;
}

/* ========================== 接收读取 ========================== */

/**
 * @brief 清空模块原始接收环形缓冲与半包文本/IPD 解析状态。
 * @note  已经解析成 TCP 应用数据的 tcp_rx_buf 不清空, 避免丢掉主循环尚未取走的下行数据。
 */
void ESP_RX_Flush(void)
{
    esp_rx.head = 0;
    esp_rx.tail = 0;
    urc_len = 0;
    esp_rx_reset_request = 0U;

    ipd_active = 0;
    ipd_remain = 0;
    ipd_link = -1;

    evt_prompt = 0;
    evt_send_ok = 0;
    evt_send_fail = 0;
    evt_at_ok = 0;
    evt_at_error = 0;
}

/** @brief 返回环形缓冲中当前可读字节数 */
int ESP_RX_Available(void)
{
    return esp_rx_available();
}

/**
 * @brief  从环形缓冲非阻塞读取最多 max_len 字节
 * @retval 实际读取的字节数; out 末尾追加 '\0'
 */
int ESP_RX_Read(char *out, size_t max_len)
{
    size_t i = 0;
    while (i < max_len && esp_rx_available() > 0)
    {
        out[i++] = (char)esp_rx_pop();
    }
    out[i] = '\0';
    return (int)i;
}

/** @brief TCP 应用数据环形缓冲中当前可读字节数 */
int ESP_TcpRxAvailable(void)
{
    int ret = (int)tcp_rx_head - (int)tcp_rx_tail;
    if (ret < 0)
    {
        ret += (int)ESP_TCP_RX_BUF_SIZE;
    }
    return ret;
}

/**
 * @brief  从 TCP 下行缓冲非阻塞读取最多 max_len-1 字节, 并在末尾补 '\0'
 * @param  out      调用方输出缓冲
 * @param  max_len  输出缓冲总容量 (必须包含结尾 '\0' 的位置)
 * @retval 实际复制的应用数据字节数; 0 表示无数据或参数非法
 */
int ESP_TcpRead(char *out, size_t max_len)
{
    size_t count;
    size_t i = 0U;

    if (out == NULL || max_len == 0U)
    {
        return 0;
    }

    count = (size_t)ESP_TcpRxAvailable();
    if (count > (max_len - 1U))
    {
        count = max_len - 1U;
    }

    while (i < count)
    {
        out[i] = tcp_rx_buf[tcp_rx_tail];
        tcp_rx_tail = (uint16_t)((tcp_rx_tail + 1U) % ESP_TCP_RX_BUF_SIZE);
        i++;
    }
    out[i] = '\0';

    return (int)i;
}

/**
 * @brief  窥视当前缓冲全部内容 (不推进读指针)
 * @return 指向内部静态缓冲的指针, 非线程安全, 仅调试用
 */
const char* ESP_RX_Peek(void)
{
    static char peek_buf[ESP_RX_BUF_SIZE + 1];
    uint16_t h = esp_rx.head;
    uint16_t t = esp_rx.tail;
    size_t i = 0;
    while (t != h)
    {
        peek_buf[i++] = (char)esp_rx.buf[t];
        t = (t + 1) % ESP_RX_BUF_SIZE;
    }
    peek_buf[i] = '\0';
    return peek_buf;
}

/**
 * @brief  阻塞等待并读取第一波到达的数据, 读到即返回 (不会循环读满 out_len)
 * @retval 实际读取字节数; 超时返回 0
 */
int ESP_GetResponse(char *out, size_t out_len, uint32_t timeout_ms)
{
    uint32_t start = HAL_GetTick();
    size_t pos = 0;
    while (HAL_GetTick() - start < timeout_ms)
    {
        while (esp_rx_available() > 0 && pos < out_len - 1)
        {
            out[pos++] = (char)esp_rx_pop();
        }
        if (pos > 0) break;        /* 拿到首批数据即返回, 不等待后续 */
        HAL_Delay(10);
    }
    out[pos] = '\0';
    return (int)pos;
}

/* ========================== 发送 ========================== */

/** @brief 原始字节阻塞发送 (HAL_UART_Transmit, HAL_MAX_DELAY) */
static int esp_write_raw(const char *data, size_t len)
{
    HAL_UART_Transmit(&huart2, (uint8_t *)data, len, HAL_MAX_DELAY);
    return (int)len;
}

/**
 * @brief  格式化后发送到 ESP8266 (不自动追加 \r\n, 由调用方决定)
 * @retval vsnprintf 返回的格式化长度 (已发送)
 */
int ESP_Printf(const char *fmt, ...)
{
    char tmp[ESP_TX_BUF_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) esp_write_raw(tmp, (size_t)n);
    return n;
}

/* ========================== AT 指令封装 ========================== */

/**
 * @brief  发送 AT 指令并等待完整状态行 OK/ERROR (不捕获响应内容)
 * @note   终止状态由 esp_feed_input() 按完整文本行识别, 不会扫描 +IPD 负载。
 */
HAL_StatusTypeDef ESP_SendAT(const char *cmd, uint32_t timeout_ms)
{
    char line[256];
    uint32_t start;

    if (cmd == NULL)
    {
        return HAL_ERROR;
    }

    esp_at_prepare();
    esp_write_raw(cmd, strlen(cmd));
    esp_write_raw("\r\n", 2);

    start = HAL_GetTick();

    while (HAL_GetTick() - start < timeout_ms)
    {
        while (esp_rx_available() > 0)
        {
            int n = ESP_RX_Read(line, sizeof(line) - 1U);
            if (n <= 0) break;

            esp_feed_input(line, n);
        }

        if (evt_at_ok != 0U)    return HAL_OK;
        if (evt_at_error != 0U) return HAL_ERROR;

        HAL_Delay(3);
    }
    return HAL_TIMEOUT;
}

/**
 * @brief  发送 AT 指令, 把完整文本响应行累积进 resp_buf, 并等待 expect 子串出现
 * @note   累积器只接收 esp_feed_input() 拆出的文本行, 不含 +IPD 数据体;
 *         expect 可跨 UART 读取块匹配 (在完整累积缓冲中查找)。
 *         expect 为 NULL 时仅在超时或命中 ERROR/FAIL 时结束。
 */
HAL_StatusTypeDef ESP_SendAT_WaitResp(const char *cmd,
                                      const char *expect,
                                      char *resp_buf, size_t resp_len,
                                      uint32_t timeout_ms)
{
    char line[256];
    uint32_t start;
    HAL_StatusTypeDef result = HAL_TIMEOUT;

    esp_at_prepare();

    if ((resp_buf != NULL) && (resp_len > 0U))
    {
        resp_buf[0] = '\0';
        at_resp_buf = resp_buf;
        at_resp_cap = resp_len;
        at_resp_pos = 0U;
    }

    if (cmd)
    {
        esp_write_raw(cmd, strlen(cmd));
        esp_write_raw("\r\n", 2);
    }

    start = HAL_GetTick();

    while (HAL_GetTick() - start < timeout_ms)
    {
        while (esp_rx_available() > 0)
        {
            int n = ESP_RX_Read(line, sizeof(line) - 1U);
            if (n <= 0) break;

            /* 同步解析同包到达的 URC; 文本行会由 at_resp_append_line() 累积。 */
            esp_feed_input(line, n);
        }

        if (expect != NULL)
        {
            if ((at_resp_pos > 0U) && (resp_buf != NULL) &&
                (strstr(resp_buf, expect) != NULL))
            {
                result = HAL_OK;
                break;
            }

            /* 响应缓冲不足或 expect 是无行结束符的 '>' 时, 用解析事件兜底。 */
            if ((strcmp(expect, "OK") == 0) && (evt_at_ok != 0U))
            {
                result = HAL_OK;
                break;
            }
            if ((strcmp(expect, ">") == 0) && (evt_prompt != 0U))
            {
                result = HAL_OK;
                break;
            }
        }

        if (evt_at_error != 0U)
        {
            result = HAL_ERROR;
            break;
        }

        HAL_Delay(3);
    }

    at_resp_buf = NULL;
    at_resp_cap = 0U;
    at_resp_pos = 0U;
    return result;
}

/**
 * @brief  发送 AT 指令并把响应实时 printf 出来, 直到 OK/ERROR 或超时
 * @note   命令层最常用的封装: 与 ESP_SendAT 的区别是会把响应打印到控制台;
 *         命中 OK/ERROR 后再排空 ~200ms 尾部即提前返回, 不必等满 timeout
 */
HAL_StatusTypeDef ESP_ExecAndPrint(const char *cmd, uint32_t timeout_ms)
{
    char line[256];
    uint32_t start;
    uint32_t done_tick = 0;          /* 命中 OK/ERROR 的时刻 */
    HAL_StatusTypeDef final = HAL_TIMEOUT;

    esp_at_prepare();
    if (cmd) ESP_Printf("%s\r\n", cmd);

    start = HAL_GetTick();

    while (HAL_GetTick() - start < timeout_ms)
    {
        while (esp_rx_available() > 0)
        {
            int n = ESP_RX_Read(line, sizeof(line) - 1U);
            if (n <= 0) break;
            line[n] = '\0';
            printf("%s", line);

            /* 命令执行期间到达的链路/WiFi URC 同样需要更新状态 */
            esp_feed_input(line, n);
        }

        if ((done_tick == 0U) && (evt_at_ok != 0U))
        {
            final = HAL_OK;
            done_tick = HAL_GetTick();
        }
        else if ((done_tick == 0U) && (evt_at_error != 0U))
        {
            final = HAL_ERROR;
            done_tick = HAL_GetTick();
        }

        /* 命中终止符后排空尾部一小段时间, 然后提前结束 */
        if (done_tick != 0U && (HAL_GetTick() - done_tick) > 200U) break;
        HAL_Delay(20);
    }
    return final;
}

/**
 * @brief AT 事务失败时统一输出接收侧诊断计数和接线提示。
 * @note  rx_wait 是调用结束后缓冲中的残留字节数；正常超时时通常为 0。
 *        UART errors 增长多为波特率/电平/接线问题，RX drop 增长则说明有数据但处理不及时。
 */
static void esp_log_at_failure(const char *operation, HAL_StatusTypeDef status)
{
    printf("[NET] %s failed (%d): rx_wait=%d, RX drop=%lu, UART errors=%lu\r\n",
           operation, (int)status, ESP_RX_Available(),
           (unsigned long)ESP_GetRxDropCount(),
           (unsigned long)ESP_GetUartErrorCount());

    if (status == HAL_TIMEOUT)
    {
        printf("[NET] no valid AT reply; check PA2->ESP_RXD, PA3<-ESP_TXD, GND,\r\n"
               "      3V3/EN power and 115200 8N1. Shell test: esp8266 test\r\n");
    }
}

/* ========================================================================
 *                  自动联网 + TCP Server + 数据发送
 * ======================================================================== */

/**
 * @brief 从响应文本中提取 key 之后第一个双引号内的字符串
 * @retval 0=成功; -1=未找到或缓冲不足
 */
static int esp_extract_quoted(const char *text, const char *key,
                              char *out, size_t out_len)
{
    const char *p;
    const char *q;
    size_t i = 0;

    if (text == NULL || key == NULL || out == NULL || out_len == 0U)
    {
        return -1;
    }

    p = strstr(text, key);
    if (p == NULL)
    {
        return -1;
    }

    q = strchr(p + strlen(key), '"');
    if (q == NULL)
    {
        return -1;
    }
    q++;

    while (q[i] != '\0' && q[i] != '"' && (i + 1U) < out_len)
    {
        out[i] = q[i];
        i++;
    }

    if (q[i] != '"')
    {
        return -1;      /* 缓冲不足或字符串未正常结束 */
    }

    out[i] = '\0';
    return 0;
}

/**
 * @brief 定位 +CWJAP 数据行中第 field_index 个逗号分隔字段的起点
 * @note   只把引号外的逗号当作分隔符, 因此 SSID/BSSID 内即使有逗号也不会错位。
 *         字段序号: 0=SSID, 1=BSSID, 2=channel, 3=RSSI, 之后为新版固件扩展字段。
 */
static const char *esp_cwjap_field_ptr(const char *payload, uint8_t field_index)
{
    const char *p = payload;
    uint8_t field = 0U;
    uint8_t in_quotes = 0U;

    if (payload == NULL)
    {
        return NULL;
    }
    if (field_index == 0U)
    {
        return payload;
    }

    while (*p != '\0' && *p != '\r' && *p != '\n')
    {
        /* AT 字符串中的引号可能以反斜杠转义, 转义字符和下一字符整体跳过 */
        if (*p == '\\' && p[1] != '\0')
        {
            p += 2;
            continue;
        }

        if (*p == '"')
        {
            in_quotes = (uint8_t)(in_quotes ^ 1U);
        }
        else if (*p == ',' && in_quotes == 0U)
        {
            field++;
            if (field == field_index)
            {
                return p + 1;
            }
        }
        p++;
    }

    return NULL;
}

/**
 * @brief 解析 AT+CWJAP? 响应中的 SSID、信道与 RSSI
 * @note   基础格式: +CWJAP:"SSID","BSSID",channel,rssi
 *         新版 ESP-AT 可能在 RSSI 后追加 pci_en/reconn_interval/... 等字段,
 *         因此 channel/RSSI 必须固定取第 3/4 个字段 (index=2/3),
 *         不能取最后一个逗号后的值。
 */
static void esp_parse_cwjap(const char *resp)
{
    const char *marker;
    const char *payload;
    const char *channel_ptr;
    const char *rssi_ptr;
    char ssid[ESP_SSID_MAX_LEN + 1U];
    int channel;
    int rssi;

    if (resp == NULL)
    {
        return;
    }

    marker = strstr(resp, "+CWJAP:");
    if (marker == NULL)
    {
        return;
    }

    payload = marker + strlen("+CWJAP:");

    /* SSID 与 RSSI 独立更新: 其中一个字段异常时不应把另一个也一起丢弃 */
    if (esp_extract_quoted(resp, "+CWJAP:", ssid, sizeof(ssid)) == 0 &&
        ssid[0] != '\0')
    {
        ESP_SetSsid(ssid);
    }

    channel_ptr = esp_cwjap_field_ptr(payload, 2U);
    if (channel_ptr != NULL && *channel_ptr != '\0')
    {
        channel = atoi(channel_ptr);
        if (channel >= 1 && channel <= 14)
        {
            sta_channel = channel;
        }
    }

    rssi_ptr = esp_cwjap_field_ptr(payload, 3U);
    if (rssi_ptr == NULL || *rssi_ptr == '\0')
    {
        return;
    }

    rssi = atoi(rssi_ptr);
    if (rssi < -120 || rssi > -10)
    {
        return;
    }

    sta_rssi = rssi;
}

HAL_StatusTypeDef ESP_QueryLinkInfo(uint32_t timeout_ms)
{
    static char resp[256];   /* SSID+BSSID 等字段约 100 字节; static 降低栈峰值 */
    HAL_StatusTypeDef ret;

    resp[0] = '\0';
    ret = ESP_SendAT_WaitResp("AT+CWJAP?", "OK",
                              resp, sizeof(resp), timeout_ms);

    /* 即使模块最终回 ERROR/TIMEOUT, 只要响应里带了有效字段仍可更新显示 */
    if (strstr(resp, "+CWJAP:") != NULL)
    {
        esp_parse_cwjap(resp);
    }

    return ret;
}

/* ========================================================================
 *                        外网天气 HTTP 客户端
 * ======================================================================== */

uint8_t ESP_GetWeather(ESP_Weather_t *out)
{
    if (out == NULL)
    {
        return 0U;
    }

    *out = weather_cache;
    return (weather_cache.version > 0U) ? 1U : 0U;
}

uint32_t ESP_WeatherVersion(void)
{
    return weather_cache.version;
}

void ESP_WeatherGetLocation(char *latitude, size_t lat_len,
                            char *longitude, size_t lon_len)
{
    if (latitude != NULL && lat_len > 0U)
    {
        strncpy(latitude, wx_lat, lat_len - 1U);
        latitude[lat_len - 1U] = '\0';
    }
    if (longitude != NULL && lon_len > 0U)
    {
        strncpy(longitude, wx_lon, lon_len - 1U);
        longitude[lon_len - 1U] = '\0';
    }
}

HAL_StatusTypeDef ESP_WeatherSetLocation(const char *latitude,
                                         const char *longitude)
{
    const char *lat_end;
    const char *lon_end;
    int32_t lat_x1e4;
    int32_t lon_x1e4;

    if (latitude == NULL || longitude == NULL)
    {
        return HAL_ERROR;
    }

    lat_end = fx_parse_decimal(latitude, 4U, &lat_x1e4);
    lon_end = fx_parse_decimal(longitude, 4U, &lon_x1e4);

    if (lat_end == NULL || lon_end == NULL)
    {
        return HAL_ERROR;
    }

    while (*lat_end == ' ' || *lat_end == '\t') lat_end++;
    while (*lon_end == ' ' || *lon_end == '\t') lon_end++;

    if (*lat_end != '\0' || *lon_end != '\0' ||
        lat_x1e4 < -900000 || lat_x1e4 > 900000 ||
        lon_x1e4 < -1800000 || lon_x1e4 > 1800000)
    {
        return HAL_ERROR;
    }

    (void)fx_format_scaled(wx_lat, sizeof(wx_lat), lat_x1e4, 4U);
    (void)fx_format_scaled(wx_lon, sizeof(wx_lon), lon_x1e4, 4U);

    /* 手动坐标优先, 避免下一轮自动 IP 定位覆盖; 可用 weather auto on 恢复 */
    wx_loc_source = ESP_WX_LOC_SRC_MANUAL;
    wx_loc_auto = 0U;
    return HAL_OK;
}

uint8_t ESP_WeatherLocationSource(void)
{
    return wx_loc_source;
}

uint8_t ESP_WeatherAutoLocateEnabled(void)
{
    return wx_loc_auto;
}

void ESP_WeatherSetAutoLocate(uint8_t enable)
{
    wx_loc_auto = (enable != 0U) ? 1U : 0U;
    if (wx_loc_auto != 0U)
    {
        /* 重新使能后强制刷新一次出口 IP 坐标; 刷新成功前沿用当前坐标 */
        wx_loc_resolved = 0U;
    }
}

/**
 * @brief 打印 HTTP 响应摘要和 USART2 接收计数，用于区分外网响应异常与串口丢字节。
 * @note  只转储正文前 160 字节；数据按文本输出，%.*s 不会把响应中的 '%' 当格式符。
 */
static void wx_log_response_diag(const char *tag)
{
    const char *header_end;
    const char *body;
    const char *line_end;
    const char *buf_end = wx_rx_buf + wx_rx_len;
    size_t body_len;

    printf("%s diag: link=%d bytes=%u rx_wait=%d RXdrop=%lu UARTerr=%lu\r\n",
           tag, (int)wx_link_id, (unsigned)wx_rx_len, ESP_RX_Available(),
           (unsigned long)ESP_GetRxDropCount(),
           (unsigned long)ESP_GetUartErrorCount());

    if (wx_rx_len == 0U)
    {
        return;
    }

    if (strncmp(wx_rx_buf, "HTTP/", 5U) == 0)
    {
        line_end = strstr(wx_rx_buf, "\r\n");
        if ((line_end != NULL) && (line_end <= buf_end))
        {
            printf("%s status: %.*s\r\n", tag,
                   (int)(line_end - wx_rx_buf), wx_rx_buf);
        }
    }

    header_end = strstr(wx_rx_buf, "\r\n\r\n");
    body = wx_rx_buf;
    if ((header_end != NULL) && (header_end + 4 <= buf_end))
    {
        body = header_end + 4;
    }

    if (body > buf_end)
    {
        body = buf_end;
    }

    body_len = (size_t)(buf_end - body);
    if (body_len > 160U)
    {
        body_len = 160U;
    }

    if (body_len > 0U)
    {
        printf("%s body[%u]: %.*s\r\n", tag, (unsigned)body_len,
               (int)body_len, body);
    }
}

/** @brief 在 "current":{...} 对象中定位 "key": 后的数值起点 */
static const char *wx_number_field(const char *current_obj, const char *key)
{
    char pattern[32];
    const char *p;
    size_t key_len = strlen(key);

    if (current_obj == NULL || key_len + 3U >= sizeof(pattern))
    {
        return NULL;
    }

    pattern[0] = '"';
    memcpy(&pattern[1], key, key_len);
    pattern[key_len + 1U] = '"';
    pattern[key_len + 2U] = ':';
    pattern[key_len + 3U] = '\0';

    p = strstr(current_obj, pattern);
    if (p == NULL)
    {
        return NULL;
    }

    p += strlen(pattern);
    while (*p == ' ')
    {
        p++;
    }

    if (*p == '-' || (*p >= '0' && *p <= '9'))
    {
        return p;
    }
    return NULL;
}

/**
 * @brief 把十进制 JSON 数值解析并放大 scale 倍 (scale 必须是 10 的幂)。
 * @note 解析在逗号/花括号处自然停止, 不要求整个字符串结束。
 */
static int wx_parse_scaled(const char *number, uint32_t scale, int32_t *out)
{
    const char *end;
    uint8_t decimals = 0U;
    uint32_t scale_check = scale;

    if ((number == NULL) || (out == NULL) || (scale == 0U))
    {
        return -1;
    }

    while (scale_check > 1U)
    {
        if ((scale_check % 10U) != 0U)
        {
            return -1;
        }
        scale_check /= 10U;
        decimals++;
    }

    end = fx_parse_decimal(number, decimals, out);
    if (end == NULL)
    {
        return -1;
    }

    /* 与旧实现的输入范围保持一致: 原始值约在 [-32768, 32767]。 */
    if ((*out > (int32_t)(32767L * (int32_t)scale)) ||
        (*out < -(int32_t)(32768L * (int32_t)scale)))
    {
        return -1;
    }

    return 0;
}

static HAL_StatusTypeDef wx_parse_response(void)
{
    const char *current;
    const char *value;
    const char *time_field;
    int32_t scaled;
    int temp_x10;
    int wind_x10;
    int humidity;
    int code;
    ESP_Weather_t next;

    current = strstr(wx_rx_buf, "\"current\":{");
    if (current == NULL)
    {
        printf("[WX] parse fail: current object missing, %u bytes\r\n",
               (unsigned)wx_rx_len);
        return HAL_ERROR;
    }

    value = wx_number_field(current, "temperature_2m");
    if (value == NULL || wx_parse_scaled(value, 10, &scaled) != 0 ||
        scaled < -500 || scaled > 600)
    {
        printf("[WX] parse fail: temperature\r\n");
        return HAL_ERROR;
    }
    temp_x10 = (int)scaled;

    value = wx_number_field(current, "relative_humidity_2m");
    humidity = (value != NULL) ? atoi(value) : -1;
    if (humidity < 0 || humidity > 100)
    {
        printf("[WX] parse fail: humidity\r\n");
        return HAL_ERROR;
    }

    value = wx_number_field(current, "weather_code");
    code = (value != NULL) ? atoi(value) : -1;
    if (code < 0 || code > 99)
    {
        printf("[WX] parse fail: weather code\r\n");
        return HAL_ERROR;
    }

    wind_x10 = (int)ESP_WX_WIND_INVALID_X10;
    value = wx_number_field(current, "wind_speed_10m");
    if (value != NULL && wx_parse_scaled(value, 10, &scaled) == 0 &&
        scaled >= 0 && scaled <= 2000)
    {
        wind_x10 = (int)scaled;
    }

    next = weather_cache;
    next.temp_x10 = (int16_t)temp_x10;
    next.humidity = (uint8_t)humidity;
    next.code = (uint8_t)code;
    next.wind_x10 = (uint16_t)wind_x10;
    next.state = ESP_WX_STATE_OK;
    next.version = weather_cache.version + 1U;

    time_field = strstr(current, "\"time\":\"");
    if (time_field != NULL)
    {
        /* "time":"2026-12-19T13:00" -> 取 T 后的 HH:MM */
        time_field += 8U;
        if (strlen(time_field) >= 16U &&
            time_field[4] == '-' && time_field[10] == 'T')
        {
            memcpy(next.obs_time, &time_field[11], 5U);
            next.obs_time[5] = '\0';
        }
    }

    fx_parts_t temp_parts = fx_parts(temp_x10, 10U);

    weather_cache = next;

    printf("[WX] OK %s%lu.%luC H%u%% code%u wind %u.%01u m/s @%s\r\n",
           temp_parts.negative ? "-" : "",
           (unsigned long)temp_parts.whole,
           (unsigned long)temp_parts.fraction,
           (unsigned)humidity, (unsigned)code,
           (unsigned)(wind_x10 / 10), (unsigned)(wind_x10 % 10),
           weather_cache.obs_time);
    return HAL_OK;
}

/** @brief 从 CIPMUX 0~4 中选一个未被 App mask 占用的 link, 优先 4 */
static int8_t wx_pick_link(void)
{
    int id;

    for (id = (int)ESP_TCP_LINK_MAX - 1; id >= 0; id--)
    {
        if ((tcp_link_mask & (uint8_t)(1U << id)) == 0U)
        {
            return (int8_t)id;
        }
    }
    return -1;
}

/**
 * @brief 在动态空闲 link 上发起一次 HTTP/1.0 GET, 响应体写入 wx_rx_buf
 * @param tag 日志前缀, 如 "[WX]" / "[LOC]"
 * @param complete_marker 可为 NULL; 出现该字符串时提前结束接收
 * @retval HAL_OK=收到非空响应体 (仍可能是 HTTP 4xx, 由调用方解析判定)
 */
static HAL_StatusTypeDef wx_http_get(const char *tag,
                                     const char *host,
                                     const char *path,
                                     uint32_t recv_timeout_ms,
                                     const char *complete_marker)
{
    static char req[ESP_WX_REQ_BUF_SIZE];
    static char resp[256];
    static char chunk[160];
    char cmd[48];
    int id;
    int req_len;
    HAL_StatusTypeDef result = HAL_ERROR;
    HAL_StatusTypeDef connect_ret;

    if (tag == NULL || host == NULL || path == NULL)
    {
        return HAL_ERROR;
    }

    if (wifi_state != ESP_WIFI_CONNECTED)
    {
        printf("%s skipped: WiFi not connected\r\n", tag);
        return HAL_ERROR;
    }

    if (wx_link_id >= 0)
    {
        if (wx_wait_chunk_start != 0U)
        {
            /* 恢复原事务时必须沿用首次调用的标签和完成标记，不能使用新传入的参数。 */
            if (wx_active_tag != NULL)
            {
                tag = wx_active_tag;
            }
            if (wx_active_marker != NULL)
            {
                complete_marker = wx_active_marker;
            }
            goto wx_http_wait_chunk;
        }
        printf("%s link busy, HTTP transaction already in progress\r\n", tag);
        return HAL_BUSY;
    }

    id = wx_pick_link();
    if (id < 0)
    {
        printf("%s no free CIPMUX link (all App links busy)\r\n", tag);
        return HAL_ERROR;
    }

    wx_link_id = (int8_t)id;
    wx_closed = 0U;
    wx_rx_len = 0U;
    wx_rx_buf[0] = '\0';

    /* 清理可能残留的同名 link; 已关闭时模块回 ERROR, 可忽略 */
    resp[0] = '\0';
    snprintf(cmd, sizeof(cmd), "AT+CIPCLOSE=%d", id);
    (void)ESP_SendAT_WaitResp(cmd, "OK", resp, sizeof(resp), 1500U);
    wx_closed = 0U;
    wx_rx_len = 0U;
    wx_rx_buf[0] = '\0';

    wx_active_tag = tag;
    wx_active_marker = complete_marker;

    snprintf(cmd, sizeof(cmd), "AT+CIPSTART=%d,\"TCP\",\"%s\",80", id, host);
    printf("%s connecting link %d to %s:80 ...\r\n", tag, id, host);

    resp[0] = '\0';
    connect_ret = ESP_SendAT_WaitResp(cmd, "OK", resp, sizeof(resp),
                                      ESP_WX_CONNECT_MS);
    if (connect_ret != HAL_OK)
    {
        printf("%s connect failed (%d): %s\r\n",
               tag, (int)connect_ret, resp);
        wx_log_response_diag(tag);
        goto wx_http_cleanup;
    }

    req_len = snprintf(req, sizeof(req),
                       "GET %s HTTP/1.0\r\n"
                       "Host: %s\r\n"
                       "User-Agent: STM32-Health/1.0\r\n"
                       "Accept: application/json\r\n"
                       "Connection: close\r\n"
                       "\r\n",
                       path, host);

    if (req_len <= 0 || (size_t)req_len >= sizeof(req))
    {
        printf("%s request buffer too small (%d)\r\n", tag, req_len);
        goto wx_http_cleanup;
    }

    snprintf(cmd, sizeof(cmd), "AT+CIPSEND=%d,%d", id, req_len);
    resp[0] = '\0';
    if (ESP_SendAT_WaitResp(cmd, ">", resp, sizeof(resp),
                            ESP_WX_SEND_MS) != HAL_OK)
    {
        printf("%s CIPSEND failed: %s", tag, resp);
        goto wx_http_cleanup;
    }

    esp_write_raw(req, (size_t)req_len);
    printf("%s request sent (%d bytes), waiting response...\r\n",
           tag, req_len);

    wx_wait_deadline = HAL_GetTick() + recv_timeout_ms;

wx_http_wait_chunk:
    wx_wait_chunk_start = HAL_GetTick();

    while ((HAL_GetTick() - wx_wait_chunk_start) < ESP_WX_CHUNK_MS)
    {
        while (esp_rx_available() > 0)
        {
            int n = ESP_RX_Read(chunk, sizeof(chunk) - 1U);
            if (n <= 0)
            {
                break;
            }
            esp_feed_input(chunk, n);
        }

        if (wx_closed != 0U || wx_link_id < 0)
        {
            break;
        }
        if (wifi_state != ESP_WIFI_CONNECTED)
        {
            goto wx_http_cleanup;
        }
        if (complete_marker != NULL &&
            strstr(wx_rx_buf, complete_marker) != NULL)
        {
            break;
        }

        HAL_Delay(2);
    }

    if (wx_rx_len > 0U &&
        (complete_marker == NULL ||
         strstr(wx_rx_buf, complete_marker) != NULL))
    {
        result = HAL_OK;
        goto wx_http_cleanup;
    }

    if (HAL_GetTick() >= wx_wait_deadline)
    {
        if (wx_rx_len == 0U)
        {
            printf("%s no HTTP payload received\r\n", tag);
        }
        else
        {
            printf("%s recv timeout (%lu ms, %u bytes so far)\r\n",
                   tag, (unsigned long)recv_timeout_ms, (unsigned)wx_rx_len);
        }
        wx_log_response_diag(tag);
        goto wx_http_cleanup;
    }

    if (wx_closed != 0U || wx_link_id < 0)
    {
        if (wx_rx_len == 0U)
        {
            printf("%s connection closed before payload\r\n", tag);
            wx_log_response_diag(tag);
            goto wx_http_cleanup;
        }
        result = HAL_OK;
        goto wx_http_cleanup;
    }

    return HAL_BUSY;

wx_http_cleanup:
    /* 保持 wx_link_id 直到 CIPCLOSE 响应被 URC 解析器识别为当前 HTTP link */
    if (wx_link_id >= 0)
    {
        snprintf(cmd, sizeof(cmd), "AT+CIPCLOSE=%d", (int)wx_link_id);
        resp[0] = '\0';
        (void)ESP_SendAT_WaitResp(cmd, "OK", resp, sizeof(resp), 1500U);
    }

    wx_link_id = -1;
    wx_closed = 0U;
    wx_wait_chunk_start = 0U;
    wx_wait_deadline = 0U;
    wx_active_tag = NULL;
    wx_active_marker = NULL;
    return result;
}

/** @brief 保存 IP 定位服务回显的 query 字段 (出口 IP), 仅用于日志证据链 */
static void wx_locate_save_ip(void)
{
    const char *field = strstr(wx_rx_buf, "\"query\":\"");
    size_t i = 0U;

    wx_loc_ip[0] = '\0';
    if (field == NULL)
    {
        return;
    }

    field += 9U; /* strlen("\"query\":\"") */
    while (field[i] != '\0' && field[i] != '"' &&
           (i + 1U) < sizeof(wx_loc_ip))
    {
        wx_loc_ip[i] = field[i];
        i++;
    }
    wx_loc_ip[i] = '\0';
}

static HAL_StatusTypeDef wx_locate_parse(void)
{
    const char *lat_text;
    const char *lon_text;
    int32_t lat_x1e4;
    int32_t lon_x1e4;

    lat_text = wx_number_field(wx_rx_buf, "lat");
    lon_text = wx_number_field(wx_rx_buf, "lon");

    if (lat_text == NULL || lon_text == NULL ||
        fx_parse_decimal(lat_text, 4U, &lat_x1e4) == NULL ||
        fx_parse_decimal(lon_text, 4U, &lon_x1e4) == NULL)
    {
        printf("[LOC] parse fail: lat_field=%u lon_field=%u, %u bytes\r\n",
               (unsigned)(lat_text != NULL),
               (unsigned)(lon_text != NULL),
               (unsigned)wx_rx_len);
        wx_log_response_diag("[LOC]");
        return HAL_ERROR;
    }

    if (lat_x1e4 < -900000 || lat_x1e4 > 900000 ||
        lon_x1e4 < -1800000 || lon_x1e4 > 1800000)
    {
        printf("[LOC] invalid coordinates: %.16s,%.16s\r\n",
               lat_text, lon_text);
        wx_log_response_diag("[LOC]");
        return HAL_ERROR;
    }

    (void)fx_format_scaled(wx_lat, sizeof(wx_lat), lat_x1e4, 4U);
    (void)fx_format_scaled(wx_lon, sizeof(wx_lon), lon_x1e4, 4U);
    wx_locate_save_ip();

    wx_loc_source = ESP_WX_LOC_SRC_IP;
    wx_loc_resolved = 1U;

    printf("[LOC] IP=%s coords=%s,%s (city-level; manual loc overrides)\r\n",
           (wx_loc_ip[0] != '\0') ? wx_loc_ip : "unknown",
           wx_lat, wx_lon);
    return HAL_OK;
}

HAL_StatusTypeDef ESP_WeatherLocate(void)
{
    HAL_StatusTypeDef result;

    /* 不能在别的 HTTP 事务进行中用 LOC 的 tag/marker 恢复接收。 */
    if ((wx_link_id >= 0) || (wx_phase != WX_PHASE_IDLE))
    {
        return HAL_BUSY;
    }

    wx_phase = WX_PHASE_LOCATE;

    /* shell 手动命令没有后续状态机轮询，在这里把 7s 接收窗口跑完。 */
    do
    {
        result = wx_http_get("[LOC]", ESP_WX_LOC_HOST, ESP_WX_LOC_PATH,
                             ESP_WX_LOC_RECV_MS, "}");
    } while (result == HAL_BUSY);

    if (result == HAL_OK)
    {
        result = wx_locate_parse();
    }

    if (result != HAL_OK)
    {
        printf("[LOC] IP locate failed; keeping %s,%s\r\n",
               wx_lat, wx_lon);
    }

    wx_phase = WX_PHASE_IDLE;
    return result;
}

HAL_StatusTypeDef ESP_WeatherUpdate(void)
{
    static char path[256];
    int path_len;
    HAL_StatusTypeDef result = HAL_ERROR;

    if (wifi_state != ESP_WIFI_CONNECTED)
    {
        printf("[WX] skipped: WiFi not connected\r\n");
        return HAL_ERROR;
    }

    weather_cache.state = ESP_WX_STATE_BUSY;

    if (wx_phase == WX_PHASE_IDLE)
    {
        wx_phase = ((wx_loc_auto != 0U) && (wx_loc_resolved == 0U))
                   ? WX_PHASE_LOCATE
                   : WX_PHASE_FORECAST;
    }

    if (wx_phase == WX_PHASE_LOCATE)
    {
        result = wx_http_get("[LOC]", ESP_WX_LOC_HOST, ESP_WX_LOC_PATH,
                             ESP_WX_LOC_RECV_MS, "}");
        if (result == HAL_BUSY)
        {
            /* 阶段保持 LOCATE；主循环下轮仍用同一 tag/marker 恢复。 */
            return HAL_BUSY;
        }

        if (result == HAL_OK)
        {
            (void)wx_locate_parse();
        }

        if (wifi_state != ESP_WIFI_CONNECTED)
        {
            wx_phase = WX_PHASE_IDLE;
            return result;
        }

        /* 无论定位成功、响应非法还是网络失败，都继续本次天气预报，沿用旧坐标。 */
        wx_phase = WX_PHASE_FORECAST;
    }

    /* FORECAST 阶段重入时也重新生成 path；wx_http_get 恢复活动事务时不会重新发送它。 */
    path_len = snprintf(
        path, sizeof(path),
        "/v1/forecast?latitude=%s&longitude=%s"
        "&current=temperature_2m,relative_humidity_2m,weather_code,"
        "wind_speed_10m&wind_speed_unit=ms&timezone=auto",
        wx_lat, wx_lon);

    if (path_len <= 0 || (size_t)path_len >= sizeof(path))
    {
        printf("[WX] path buffer too small (%d)\r\n", path_len);
        wx_phase = WX_PHASE_IDLE;
        if (weather_cache.state == ESP_WX_STATE_BUSY)
        {
            weather_cache.state = ESP_WX_STATE_FAILED;
        }
        return HAL_ERROR;
    }

    result = wx_http_get("[WX]", ESP_WX_HOST, path,
                         ESP_WX_RECV_MS, "}}");
    if (result == HAL_BUSY)
    {
        /* 阶段保持 FORECAST，不能在下轮重新进入 LOCATE。 */
        return HAL_BUSY;
    }

    if (result == HAL_OK)
    {
        result = wx_parse_response();
        if (result != HAL_OK)
        {
            wx_log_response_diag("[WX]");
        }
    }

    wx_phase = WX_PHASE_IDLE;

    if (result == HAL_OK)
    {
        weather_cache.state = ESP_WX_STATE_OK;
    }
    else if (weather_cache.state == ESP_WX_STATE_BUSY)
    {
        weather_cache.state = ESP_WX_STATE_FAILED;
    }
    return result;
}

/**
 * @brief 查询并在串口打印 STA 接口 IP (App 连接时需要填写)
 * @retval 0=已拿到有效 IP; -1=查询失败或尚未获取到 IP
 */
static int esp_net_print_ip(void)
{
    static char resp[220];   /* CIPSTA 三行应答约 110 字节; static 降低栈峰值 */
    char ip[20];

    resp[0] = '\0';
    if (ESP_SendAT_WaitResp("AT+CIPSTA?", "OK",
                            resp, sizeof(resp), 3000U) != HAL_OK)
    {
        printf("[NET] query STA IP failed\r\n");
        return -1;
    }

    if (esp_extract_quoted(resp, "+CIPSTA:ip:", ip, sizeof(ip)) != 0 ||
        ip[0] == '\0' || strcmp(ip, "0.0.0.0") == 0)
    {
        printf("[NET] associated, waiting for DHCP IP...\r\n");
        return -1;
    }

    strncpy(sta_ip, ip, sizeof(sta_ip) - 1);
    sta_ip[sizeof(sta_ip) - 1] = '\0';

    printf("\r\n");
    printf("[NET] ===================================================\r\n");
    printf("[NET] WiFi ready. ESP8266 IP: %s, TCP port: %u\r\n",
           ip, (unsigned)ESP_TCP_PORT);
    printf("[NET] Phone must join the same hotspot, enter this IP in App.\r\n");
    printf("[NET] ===================================================\r\n\r\n");
    return 0;
}

/**
 * @brief 配网成功后等待 DHCP 并刷新 sta_ip
 * @retval 1=已取得非 0 IP; 0=超时仍未取得
 */
static uint8_t esp_wait_sta_ip(uint32_t timeout_ms)
{
    uint32_t start = HAL_GetTick();

    do
    {
        if (esp_net_print_ip() == 0)
        {
            return 1U;
        }
        HAL_Delay(300U);
    } while ((HAL_GetTick() - start) < timeout_ms);

    return 0U;
}

/**
 * @brief 若 CONNECTED 事件在尚无 IP 时已发出, IP 就绪后补一个同状态事件。
 * @note  NetApp 按 event id 去重; 不递增 id 时, App 永远收不到带 IPv4 的成功帧。
 */
static void esp_prov_notify_ip_ready(void)
{
    if ((prov_active != 0U) && (prov_ip_event_pending != 0U) &&
        (sta_ip[0] != '\0') && (strcmp(sta_ip, "0.0.0.0") != 0))
    {
        prov_ip_event_pending = 0U;
        prov_event_id++;
    }
}

/**
 * @brief 把 JOINING 迁移到 CONNECTED, 并在事件递增前尽量取得 IP。
 * @note  阻塞 CWJAP 成功路径和 URC(GOT IP) 后的已联网主分支都会调用。
 */
static void esp_prov_mark_connected(void)
{
    uint8_t ip_ready;

    if (prov_state != ESP_PROV_JOINING)
    {
        return;
    }

    ip_ready = esp_wait_sta_ip(ESP_PROV_IP_WAIT_MS);
    (void)ESP_QueryLinkInfo(ESP_NET_INFO_TIMEOUT_MS);

    prov_state = ESP_PROV_CONNECTED;
    prov_code = ESP_PROV_CODE_OK;
    prov_connected_tick = HAL_GetTick();
    prov_join_start_tick = 0U;
    prov_ap_shutdown_done = 0U;
    prov_ip_event_pending = (ip_ready == 0U) ? 1U : 0U;
    prov_event_id++;

    net_ip_shown = ip_ready;
    net_last_info_tick = HAL_GetTick();
    net_last_step_tick = 0U;

    printf("[NET] provisioning join OK (ip_ready=%u)\r\n",
           (unsigned)ip_ready);
}

/**
 * @brief 中止一个跨主循环分片的天气 HTTP 事务, 避免配网 CWJAP 与其共用 AT 通道。
 */
static void esp_weather_abort_transaction(void)
{
    int aborted_link = (int)wx_link_id;

    if (aborted_link >= 0)
    {
        char cmd[48];
        static char resp[160];

        (void)snprintf(cmd, sizeof(cmd), "AT+CIPCLOSE=%d", aborted_link);
        resp[0] = '\0';
        (void)ESP_SendAT_WaitResp(cmd, "OK", resp, sizeof(resp), 1500U);

        /* 若 HTTP/+IPD 残帧未在超时前走完, 不能保留旧长度状态; 否则关闭后
           到达的 AT 响应会继续被当成该 link 的 payload。只清理对应天气 link。 */
        if ((ipd_active != 0U) && ((int)ipd_link == aborted_link))
        {
            ipd_active = 0U;
            ipd_remain = 0U;
            ipd_link = -1;
            urc_len = 0U;
        }
    }

    wx_link_id = -1;
    wx_closed = 0U;
    wx_rx_len = 0U;
    wx_wait_chunk_start = 0U;
    wx_wait_deadline = 0U;
    wx_phase = WX_PHASE_IDLE;
    wx_active_tag = NULL;
    wx_active_marker = NULL;

    if (weather_cache.state == ESP_WX_STATE_BUSY)
    {
        weather_cache.state = ESP_WX_STATE_FAILED;
    }
}

/**
 * @brief shell 切换网络后立即刷新 IP/SSID/RSSI, 并同步联网状态机缓存
 * @retval 0=已取得有效 IP; -1=DHCP 尚未完成, 主循环稍后会继续查询
 */
int ESP_RefreshNetworkInfo(void)
{
    int ip_ok;

    net_ip_shown = 0U;
    net_last_info_tick = 0U;
    net_last_step_tick = 0U;

    ip_ok = esp_net_print_ip();
    if (ip_ok == 0)
    {
        net_ip_shown = 1U;
        esp_prov_notify_ip_ready();
        (void)ESP_QueryLinkInfo(ESP_NET_INFO_TIMEOUT_MS);
        net_last_info_tick = HAL_GetTick();
    }

    return ip_ok;
}

/**
 * @brief 按 ESP-AT 双引号字符串规则转义 SSID/密码
 * @note  最坏每个字符变 2 字节; out 必须至少为 src_len*2+1。
 */
static void esp_at_escape(char *out, size_t out_size,
                          const char *src, uint8_t src_len)
{
    size_t w = 0U;
    uint8_t i;

    if (out_size == 0U)
    {
        return;
    }

    for (i = 0U; i < src_len; i++)
    {
        char c = src[i];

        if ((c == '"' || c == '\\' || c == ',') && (w + 2U) < out_size)
        {
            out[w++] = '\\';
        }

        if ((w + 1U) < out_size)
        {
            out[w++] = c;
        }
        else
        {
            break;
        }
    }

    out[w] = '\0';
}

/**
 * @brief 构造 AT+CWJAP 命令; 优先使用 App/shell 最近保存的凭据
 * @retval 0=已构造有效命令; -1=没有可用 SSID
 */
static int esp_build_cwjap_cmd(char *cmd, size_t cmd_size,
                               const char **used_ssid,
                               const char **used_password)
{
    static char escaped_ssid[(ESP_SSID_MAX_LEN * 2U) + 1U];
    static char escaped_pwd[(ESP_PASSWORD_MAX_LEN * 2U) + 1U];
    const char *ssid;
    const char *password;
    uint8_t ssid_len;
    uint8_t pwd_len;

    if (prov_has_credentials != 0U && prov_ssid[0] != '\0')
    {
        ssid = prov_ssid;
        password = prov_password;
    }
    else if (ESP_WIFI_SSID[0] != '\0')
    {
        ssid = ESP_WIFI_SSID;
        password = ESP_WIFI_PASSWORD;
    }
    else
    {
        return -1;
    }

    ssid_len = (uint8_t)strlen(ssid);
    pwd_len = (uint8_t)strlen(password);

    esp_at_escape(escaped_ssid, sizeof(escaped_ssid), ssid, ssid_len);
    esp_at_escape(escaped_pwd, sizeof(escaped_pwd), password, pwd_len);

    (void)snprintf(cmd, cmd_size, "AT+CWJAP=\"%s\",\"%s\"",
                   escaped_ssid, escaped_pwd);

    if (used_ssid != NULL)
    {
        *used_ssid = ssid;
    }
    if (used_password != NULL)
    {
        *used_password = password;
    }
    return 0;
}

/**
 * @brief 执行一轮联网尝试: AT 探活 -> STA 模式 -> 状态同步/连接热点
 * @note   仅在普通 STA 模式下由 ESP_NetTask 按重试节拍调用;
 *         SoftAP 配网会话使用 esp_provision_join()。
 */
static void esp_net_join(void)
{
    static char cmd[256];
    const char *ssid = ESP_WIFI_SSID;
    const char *password = ESP_WIFI_PASSWORD;

    /* 每次到达重试节拍都重新走 AT -> CWMODE -> CWSTATE -> CWJAP。
       上一轮结束时 step 会停在 DONE; 若不复位, 后续重连会直接空返回,
       CWSTATE/CWJAP 都不会再执行, 自动回退 AP 的计数也会失去实际尝试意义。 */
    if (net_join_step == NET_JOIN_STEP_DONE)
    {
        net_join_step = NET_JOIN_STEP_AT;
    }

    while (1)
    {
        switch (net_join_step)
        {
        case NET_JOIN_STEP_AT:
        {
            HAL_StatusTypeDef at_ret = ESP_SendAT("AT", NET_JOIN_STEP_TIMEOUT_MS);

            if (at_ret != HAL_OK)
            {
                /* TIMEOUT 表示链路上没有有效响应；ERROR 仍说明模块能通信。 */
                at_channel_ok = (at_ret == HAL_TIMEOUT) ? 0U : 1U;
                esp_log_at_failure("AT ping", at_ret);
                ESP_SetWifiState(ESP_WIFI_OFF);
                net_join_step = NET_JOIN_STEP_AT;
                return;
            }

            at_channel_ok = 1U;
            net_join_step = NET_JOIN_STEP_CWMODE;
            break;
        }

        case NET_JOIN_STEP_CWMODE:
        {
            HAL_StatusTypeDef mode_ret;

            (void)ESP_SendAT("ATE0", NET_JOIN_STEP_TIMEOUT_MS);
            mode_ret = ESP_SendAT("AT+CWMODE=1", NET_JOIN_STEP_TIMEOUT_MS);
            if (mode_ret != HAL_OK)
            {
                if (mode_ret == HAL_TIMEOUT)
                {
                    at_channel_ok = 0U;
                }
                esp_log_at_failure("AT+CWMODE=1", mode_ret);
                net_join_step = NET_JOIN_STEP_AT;
                return;
            }

            (void)ESP_SendAT("AT+CWAUTOCONN=1", NET_JOIN_STEP_TIMEOUT_MS);
            net_join_step = NET_JOIN_STEP_REFRESH;
            break;
        }

        case NET_JOIN_STEP_REFRESH:
            if (ESP_RefreshWifiState(NET_JOIN_STEP_TIMEOUT_MS) == HAL_OK &&
                wifi_state == ESP_WIFI_CONNECTED)
            {
                net_join_step = NET_JOIN_STEP_DONE;
                return;
            }
            net_join_step = NET_JOIN_STEP_CWJAP;
            break;

        case NET_JOIN_STEP_CWJAP:
            if (esp_build_cwjap_cmd(cmd, sizeof(cmd), &ssid, &password) != 0)
            {
                if (!net_hint_shown)
                {
                    net_hint_shown = 1;
                    printf("[NET] No saved WiFi credential. Waiting for App provisioning;\r\n");
                    printf("      fallback AP %s/%s will start after retry threshold.\r\n",
                           ESP_PROV_AP_SSID, ESP_PROV_AP_PASSWORD);
                    printf("      Shell alternative: esp8266 connect \"<ssid>\" \"<pwd>\"\r\n");
                }
                net_join_step = NET_JOIN_STEP_DONE;
                return;
            }

            ESP_SetSsid(ssid);
            ESP_SetWifiState(ESP_WIFI_CONNECTING);

            printf("[NET] connecting to \"%s\" ...\r\n", ssid);
            HAL_StatusTypeDef ret = ESP_SendAT(cmd, NET_JOIN_CWJAP_TIMEOUT_MS);

            if (ret == HAL_OK)
            {
                printf("[NET] CWJAP accepted, waiting for URC\r\n");
            }
            else if (ret == HAL_ERROR)
            {
                ESP_SetWifiState(ESP_WIFI_OFF);
                printf("[NET] join rejected immediately; will retry\r\n");
            }
            else
            {
                printf("[NET] CWJAP not confirmed yet, keeping CONNECTING\r\n");
            }
            net_join_step = NET_JOIN_STEP_DONE;
            return;

        case NET_JOIN_STEP_DONE:
            return;

        default:
            net_join_step = NET_JOIN_STEP_AT;
            return;
        }
    }
}

/**
 * @brief 清理可能残留的连接/监听并创建 TCP Server
 * @note   STM32 单独复位而 ESP8266 未复位时, 旧监听可能仍存在, 因此先显式清理
 */
static HAL_StatusTypeDef esp_net_start_server(void)
{
    char cmd[40];

    /* 旧连接/接收缓冲从这里开始重建; 建服成功后不能再清零, 否则会丢掉
       CIPSERVER 响应前后已经到达的 "<id>,CONNECT" URC。 */
    esp_reset_links();

    (void)ESP_SendAT("AT+CIPMUX=1", 2000U);
    (void)ESP_SendAT("AT+CIPCLOSE=5", 1500U);
    (void)ESP_SendAT("AT+CIPSERVER=0", 1500U);
    (void)ESP_SendAT("AT+CIPSERVERMAXCONN=5", 1500U);

    snprintf(cmd, sizeof(cmd), "AT+CIPSERVER=1,%u", (unsigned)ESP_TCP_PORT);
    HAL_StatusTypeDef ret = ESP_SendAT(cmd, 3000U);
    if (ret != HAL_OK)
    {
        esp_log_at_failure("CIPSERVER start", ret);
        return ret;
    }

    printf("[NET] TCP server listening on port %u, waiting for App...\r\n",
           (unsigned)ESP_TCP_PORT);

    /* 给 App 接入和链路稳定留出时间, 再发起第一次外网天气查询;
       Server 重建通常意味着网络重连, 自动模式下重新做一次出口 IP 定位。 */
    if (wx_loc_auto != 0U)
    {
        wx_loc_resolved = 0U;
    }
    net_last_wx_tick = HAL_GetTick();
    net_wx_interval_ms = ESP_WX_FIRST_DELAY_MS;
    return HAL_OK;
}

/* ====================== SoftAP 配网会话实现 ====================== */

static uint8_t esp_prov_classify_result(const char *resp, HAL_StatusTypeDef ret)
{
    const char *marker;
    int reason = 0;

    if (ret == HAL_TIMEOUT)
    {
        return ESP_PROV_CODE_TIMEOUT;
    }

    if (resp != NULL)
    {
        marker = strstr(resp, "+CWJAP:");
        if (marker != NULL)
        {
            reason = atoi(marker + strlen("+CWJAP:"));
        }

        if (reason == 2)
        {
            return ESP_PROV_CODE_AUTH_FAILED;
        }
        if (reason == 3)
        {
            return ESP_PROV_CODE_AP_NOT_FOUND;
        }
        if (reason == 1 || reason == 4)
        {
            return ESP_PROV_CODE_TIMEOUT;
        }

        /* 部分 AT 固件只回 FAIL / ERROR 文本, 用关键字补充分类 */
        if (strstr(resp, "password") != NULL ||
            strstr(resp, "PASSWORD") != NULL ||
            strstr(resp, "wrong") != NULL)
        {
            return ESP_PROV_CODE_AUTH_FAILED;
        }
        if (strstr(resp, "not found") != NULL ||
            strstr(resp, "NO_AP_FOUND") != NULL)
        {
            return ESP_PROV_CODE_AP_NOT_FOUND;
        }
    }

    if (ret == HAL_ERROR)
    {
        return ESP_PROV_CODE_AT_ERROR;
    }

    return ESP_PROV_CODE_UNKNOWN;
}

/**
 * @brief 建 AP/Server 连续失败后的退避间隔：3s 起步，逐次翻倍到 30s。
 * @note  AT 通道掉线时避免每 3s 打印一次相同超时；模块恢复后最迟 30s 内重试。
 */
static uint32_t esp_prov_setup_delay_ms(void)
{
    uint32_t delay = ESP_PROV_AP_STEP_MS;
    uint8_t exponent = prov_setup_fail_count;

    while ((exponent > 0U) && (delay < ESP_PROV_AP_RETRY_MAX_MS))
    {
        delay *= 2U;
        exponent--;
    }

    if (delay > ESP_PROV_AP_RETRY_MAX_MS)
    {
        delay = ESP_PROV_AP_RETRY_MAX_MS;
    }
    return delay;
}

/** @brief 判断是否到达下一次 AP/Server 建立尝试时间，并占住本次时间戳。 */
static uint8_t esp_prov_setup_due(uint32_t now)
{
    uint32_t delay = esp_prov_setup_delay_ms();

    if ((prov_last_ap_step_tick != 0U) &&
        ((now - prov_last_ap_step_tick) < delay))
    {
        return 0U;
    }

    prov_last_ap_step_tick = now;
    return 1U;
}

static void esp_prov_setup_succeeded(void)
{
    prov_setup_fail_count = 0U;
    prov_last_ap_step_tick = 0U;
}

static void esp_prov_setup_failed(void)
{
    if (prov_setup_fail_count < 0xFFU)
    {
        prov_setup_fail_count++;
    }
}

/**
 * @brief 建立 STA+SoftAP 双模式和固定配网热点
 * @note  ESP-AT 默认 AP 网关为 192.168.4.1, DHCP 默认开启, 这里不重复改 IP。
 */
static HAL_StatusTypeDef esp_net_ensure_ap(void)
{
    static char ap_cmd[112];
    static char resp[160];
    HAL_StatusTypeDef ret;

    if (prov_ap_ready != 0U)
    {
        return HAL_OK;
    }

    ret = ESP_SendAT("AT+CWMODE=3", 3000U);
    if (ret != HAL_OK)
    {
        if (ret == HAL_TIMEOUT)
        {
            at_channel_ok = 0U;
        }
        esp_log_at_failure("AT+CWMODE=3", ret);
        return ret;
    }

    at_channel_ok = 1U;

    (void)snprintf(ap_cmd, sizeof(ap_cmd),
                   "AT+CWSAP=\"%s\",\"%s\",%u,3",
                   ESP_PROV_AP_SSID, ESP_PROV_AP_PASSWORD,
                   (unsigned)ESP_PROV_AP_CHANNEL);

    resp[0] = '\0';
    ret = ESP_SendAT_WaitResp(ap_cmd, "OK", resp, sizeof(resp), 6000U);
    if (ret != HAL_OK)
    {
        printf("[NET] CWSAP failed (%d), response:\r\n%s\r\n",
               (int)ret, resp);
        return ret;
    }

    prov_ap_ready = 1U;
    prov_state = ESP_PROV_AP_READY;
    prov_code = ESP_PROV_CODE_OK;

    printf("\r\n[NET] ===================================================\r\n");
    printf("[NET] Provisioning AP ready: SSID=%s PASSWORD=%s\r\n",
           ESP_PROV_AP_SSID, ESP_PROV_AP_PASSWORD);
    printf("[NET] Gateway/IP=%s, TCP port=%u\r\n",
           ESP_PROV_AP_IPV4, (unsigned)ESP_TCP_PORT);
    printf("[NET] In App: connect this AP, fill %s and send WiFi credentials.\r\n",
           ESP_PROV_AP_IPV4);
    printf("[NET] ===================================================\r\n\r\n");

    return HAL_OK;
}

/** @brief 使用 App/shell 保存的目标凭据执行一次 AT+CWJAP */
static void esp_provision_join(void)
{
    static char cmd[256];
    static char resp[ESP_PROV_RESP_BUF_SIZE];
    const char *ssid = NULL;
    const char *password = NULL;
    HAL_StatusTypeDef ret;
    uint8_t code;

    if (esp_build_cwjap_cmd(cmd, sizeof(cmd), &ssid, &password) != 0)
    {
        prov_join_start_tick = 0U;
        prov_state = ESP_PROV_FAILED;
        prov_code = ESP_PROV_CODE_SSID_INVALID;
        prov_event_id++;
        return;
    }

    /* prov_active=1 时 ESP_SetWifiState() 不会清空 AP 侧 link/server 状态。 */
    ESP_SetWifiState(ESP_WIFI_CONNECTING);
    ESP_SetSsid(ssid);

    prov_state = ESP_PROV_JOINING;
    prov_code = ESP_PROV_CODE_OK;
    prov_join_start_tick = HAL_GetTick();
    prov_event_id++;

    printf("[NET] provisioning join \"%s\" ...\r\n", ssid);

    resp[0] = '\0';
    ret = ESP_SendAT_WaitResp(cmd, "OK", resp, sizeof(resp), 5000U);

    if (ret == HAL_OK)
    {
        ESP_SetWifiState(ESP_WIFI_CONNECTED);

        /* 在 CONNECTED 事件递增前尽量拿到 IP; 若 DHCP 超时, helper 会置
           prov_ip_event_pending, 后续查到 IP 时补发新事件。 */
        esp_prov_mark_connected();
        return;
    }

    if (ret == HAL_TIMEOUT)
    {
        /* 不在 5s AT 等待后立即判失败: 弱网/DHCP 慢时模块可能稍后通过 URC
           报告成功。超时兜底由 esp_prov_ap_task() 的 JOINING 总超时处理。 */
        printf("[NET] CWJAP sent but no OK yet, keeping JOINING (URC-driven)\r\n");
        return;
    }

    code = esp_prov_classify_result(resp, ret);

    /* 保留 SSID 与 AP 侧 TCP 状态; 允许用户在热点尚未就绪时继续重试。 */
    ESP_SetWifiState(ESP_WIFI_OFF);
    ESP_SetSsid(ssid);

    prov_state = ESP_PROV_FAILED;
    prov_code = code;
    prov_join_start_tick = 0U;
    prov_ip_event_pending = 0U;
    prov_event_id++;
    prov_last_retry_tick = HAL_GetTick();

    printf("[NET] provisioning join failed: code=%u (%s)\r\n",
           (unsigned)code,
           (ret == HAL_TIMEOUT) ? "AT timeout" : "AT ERROR/FAIL");
    if (resp[0] != '\0')
    {
        printf("[NET] CWJAP response: %s\r\n", resp);
    }
}

/**
 * @brief STA 未连接时的配网会话任务: 建 AP -> 建 TCP Server -> 周期重试 CWJAP
 */
static void esp_prov_ap_task(uint32_t now)
{
    if (prov_ap_ready == 0U)
    {
        if (esp_prov_setup_due(now) == 0U)
        {
            return;
        }

        if (esp_net_ensure_ap() != HAL_OK)
        {
            esp_prov_setup_failed();
            return;
        }
        esp_prov_setup_succeeded();
    }

    if (tcp_server_up == 0U)
    {
        if (esp_prov_setup_due(now) == 0U)
        {
            return;
        }

        if (esp_net_start_server() != HAL_OK)
        {
            esp_prov_setup_failed();
            return;
        }

        esp_prov_setup_succeeded();
        tcp_server_up = 1U;
        net_last_info_tick = 0U;
        prov_last_retry_tick = 0U;  /* Server 就绪后立即尝试一次已有凭据 */
    }

    if (prov_has_credentials == 0U)
    {
        return;
    }

    if (prov_state == ESP_PROV_JOINING)
    {
        if (wifi_state == ESP_WIFI_CONNECTED)
        {
            /* 正常 GOT IP 后 ESP_NetTask 会走已联网分支并调用同一 helper;
               保留这里用于状态机被直接调用时的自洽性。 */
            esp_prov_mark_connected();
        }
        else if ((prov_join_start_tick != 0U) &&
                 ((now - prov_join_start_tick) >= ESP_PROV_JOIN_TIMEOUT_MS))
        {
            printf("[NET] provisioning JOINING timed out after %u ms\r\n",
                   (unsigned)ESP_PROV_JOIN_TIMEOUT_MS);

            ESP_SetWifiState(ESP_WIFI_OFF);

            prov_state = ESP_PROV_FAILED;
            prov_code = ESP_PROV_CODE_TIMEOUT;
            prov_join_start_tick = 0U;
            prov_ip_event_pending = 0U;
            prov_event_id++;
            prov_last_retry_tick = now;
        }

        /* JOINING 期间不启动另一次 CWJAP; 超时进入 FAILED 后再按重试节拍执行。 */
        return;
    }

    if (prov_last_retry_tick != 0U &&
        (now - prov_last_retry_tick) < ESP_PROV_RETRY_MS)
    {
        return;
    }

    esp_provision_join();
}

/**
 * @brief STA 已连接后的 AP 维护: 若 AP 未建立则补上; 成功状态保留一段时间后关 AP
 */
static void esp_prov_connected_task(uint32_t now)
{
    if (prov_ap_ready == 0U)
    {
        if (esp_prov_setup_due(now) == 0U)
        {
            return;
        }

        if (esp_net_ensure_ap() != HAL_OK)
        {
            esp_prov_setup_failed();
        }
        else
        {
            esp_prov_setup_succeeded();
        }
        return;
    }

    if (prov_connected_tick == 0U)
    {
        prov_connected_tick = now;
    }

    if (prov_ap_shutdown_done == 0U &&
        (now - prov_connected_tick) >= ESP_PROV_AP_HOLD_MS)
    {
        printf("[NET] Provisioning hold elapsed, closing SoftAP (CWMODE=1)\r\n");
        (void)ESP_SendAT("AT+CWMODE=1", 3000U);

        /* 模式切换会使 AP 侧监听/连接失效; 清状态后由普通已联网分支重建 Server。 */
        esp_reset_links();

        prov_ap_ready = 0U;
        prov_active = 0U;
        prov_ap_shutdown_done = 1U;
        prov_connected_tick = 0U;
        prov_join_start_tick = 0U;
        prov_ip_event_pending = 0U;
        prov_last_ap_step_tick = 0U;
        prov_setup_fail_count = 0U;
        net_last_step_tick = 0U;
    }
}

static uint8_t esp_sntp_month_number(const char *month)
{
    static const char names[12][4] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    uint8_t i;

    if (month == 0) return 0U;
    for (i = 0U; i < 12U; i++)
    {
        if (strncmp(month, names[i], 3) == 0)
        {
            return (uint8_t)(i + 1U);
        }
    }
    return 0U;
}

/**
 * @brief 解析 +CIPSNTPTIME:<asctime>，例如
 *        +CIPSNTPTIME:Mon Dec 20 15:30:00 2026
 * @note  SNTP 配置为时区 0，因此这里得到的是 UTC；北京时间偏移由应用层统一添加。
 */
static uint8_t esp_sntp_parse_time(const char *response, ESP_SntpTime_t *out)
{
    const char *line;
    char month_name[4];
    int day, hour, minute, second, year;
    int parsed;

    if ((response == 0) || (out == 0)) return 0U;

    line = strstr(response, "+CIPSNTPTIME:");
    if (line == 0) return 0U;

    parsed = sscanf(line, "+CIPSNTPTIME:%3s %d %d:%d:%d %d",
                    month_name, &day, &hour, &minute, &second, &year);
    if (parsed != 6) return 0U;

    out->month = esp_sntp_month_number(month_name);
    out->day = (uint8_t)day;
    out->hour = (uint8_t)hour;
    out->minute = (uint8_t)minute;
    out->second = (uint8_t)second;
    out->year = (uint16_t)year;

    if ((out->month == 0U) || (out->day < 1U) || (out->day > 31U) ||
        (out->hour > 23U) || (out->minute > 59U) || (out->second > 59U) ||
        (year < 2024) || (year > 2099))
    {
        return 0U;
    }

    return 1U;
}

void ESP_TimeSyncTask(uint32_t now)
{
    static char response[256];
    HAL_StatusTypeDef status;

    if (sntp_finished != 0U) return;

    if ((sntp_next_tick != 0U) &&
        ((int32_t)(now - sntp_next_tick) < 0))
    {
        return;
    }

    if (sntp_cfg_done == 0U)
    {
        /* 时区显式设为 0，避免不同 AT 固件对查询字符串是否带本地时区的理解差异。 */
        status = ESP_SendAT(
            "AT+CIPSNTPCFG=1,0,\"ntp.aliyun.com\","
            "\"cn.pool.ntp.org\",\"time.windows.com\"",
            3000U);

        if (status == HAL_OK)
        {
            sntp_cfg_done = 1U;
            sntp_attempts = 0U;
            sntp_next_tick = now + 1500U;
            printf("[SNTP] configured (UTC query)\r\n");
        }
        else
        {
            /* ERROR 通常表示该 AT 固件不支持 SNTP 命令，重试不会改变结果；
               TIMEOUT 等临时故障则按固定间隔重试有限次数。 */
            if (status == HAL_ERROR)
            {
                sntp_finished = 1U;
                printf("[SNTP] unsupported by AT firmware; "
                       "manual App/Web sync remains available\r\n");
                return;
            }

            sntp_attempts++;
            printf("[SNTP] config timeout (%u)\r\n", (unsigned)sntp_attempts);
            if (sntp_attempts >= ESP_SNTP_MAX_ATTEMPTS)
            {
                sntp_finished = 1U;
                printf("[SNTP] give up until reboot; App/Web can set time manually\r\n");
            }
            else
            {
                sntp_next_tick = now + ESP_SNTP_RETRY_MS;
            }
        }
        return;
    }

    response[0] = '\0';
    status = ESP_SendAT_WaitResp("AT+CIPSNTPTIME?",
                                 "+CIPSNTPTIME:",
                                 response, sizeof(response),
                                 ESP_SNTP_QUERY_MS);

    if ((status == HAL_OK) &&
        (esp_sntp_parse_time(response, &sntp_time) != 0U))
    {
        sntp_time_ready = 1U;
        sntp_finished = 1U;
        sntp_next_tick = 0U;
        printf("[SNTP] UTC %04u-%02u-%02u %02u:%02u:%02u\r\n",
               (unsigned)sntp_time.year, (unsigned)sntp_time.month,
               (unsigned)sntp_time.day, (unsigned)sntp_time.hour,
               (unsigned)sntp_time.minute, (unsigned)sntp_time.second);
        return;
    }

    sntp_attempts++;
    if (sntp_attempts >= ESP_SNTP_MAX_ATTEMPTS)
    {
        sntp_finished = 1U;
        printf("[SNTP] no valid time after %u attempts; "
               "manual sync remains available\r\n",
               (unsigned)sntp_attempts);
    }
    else
    {
        sntp_next_tick = now + ESP_SNTP_RETRY_MS;
    }
}

uint8_t ESP_TakeSntpTime(ESP_SntpTime_t *out)
{
    if ((out == 0) || (sntp_time_ready == 0U)) return 0U;

    *out = sntp_time;
    sntp_time_ready = 0U;
    return 1U;
}

uint8_t ESP_TimeSyncFinished(void)
{
    return sntp_finished;
}

void ESP_NetTask(void)
{
    uint32_t now = HAL_GetTick();

    if (!net_started)
    {
        net_started = 1;
        net_boot_tick = now;
        net_last_join_tick = now;
        net_last_step_tick = now;
        net_join_attempts = 0U;
        return;
    }

    /* 配网会话优先: 若天气 HTTP 事务跨主循环仍占用 link, 先关闭并释放状态,
       避免随后 CWJAP 与未完成的 +IPD/AT 响应交错。 */
    if ((prov_active != 0U) && (wx_link_id >= 0))
    {
        esp_weather_abort_transaction();
    }

    /* -------- App 刚下发凭据: 先持久化, 再确保 AP 可用并执行 CWJAP -------- */
    if (prov_request_pending != 0U)
    {
        if (prov_flash_save_pending != 0U)
        {
            uint8_t ssid_len = (uint8_t)strlen(prov_ssid);
            uint8_t pwd_len = (uint8_t)strlen(prov_password);

            /* 即使 MCU Flash 写入失败也继续本次连接; ESP-AT 的 CWJAP 仍会保存一份。 */
            (void)esp_cred_store_save(prov_ssid, ssid_len,
                                      prov_password, pwd_len);
            prov_flash_save_pending = 0U;
        }

        if (prov_ap_ready == 0U)
        {
            if (esp_prov_setup_due(now) == 0U)
            {
                return;
            }

            if (esp_net_ensure_ap() != HAL_OK)
            {
                esp_prov_setup_failed();
                return;  /* 保留 pending, 退避后继续建 AP */
            }
            esp_prov_setup_succeeded();
        }

        prov_request_pending = 0U;
        esp_provision_join();
        net_last_join_tick = HAL_GetTick();
        return;
    }

    /* ---------------- 未联网: 普通重试或 SoftAP 配网会话 ---------------- */
    if (wifi_state != ESP_WIFI_CONNECTED)
    {
        net_ip_shown = 0;

        if ((now - net_boot_tick) < ESP_NET_BOOT_WAIT_MS)
        {
            return;
        }

        if (prov_active != 0U)
        {
            esp_prov_ap_task(now);
            return;
        }

        if ((now - net_last_join_tick) < ESP_NET_JOIN_RETRY_MS)
        {
            return;
        }

        esp_net_join();
        /* 间隔从本轮尝试结束后重新计时, 避免长超时刚返回又立刻重试 */
        net_last_join_tick = HAL_GetTick();

        if (wifi_state != ESP_WIFI_CONNECTED)
        {
            /* AT 通道本身无响应时不计入“配网失败轮数”，否则会在硬件未就绪时
               提前进入 SoftAP，并由 CWMODE 超时形成重复报错。 */
            if (at_channel_ok != 0U)
            {
                if (net_join_attempts < 0xFFU)
                {
                    net_join_attempts++;
                }

                if (net_join_attempts >= ESP_NET_AP_FALLBACK_ATTEMPTS)
                {
                    ESP_EnterProvisioning();
                }
            }
        }
        else
        {
            net_join_attempts = 0U;
        }
        return;
    }

    at_channel_ok = 1U;
    net_join_attempts = 0U;

    /* GOT IP 后主状态机直接进入已联网分支; 必须在这里完成配网 JOINING→
       CONNECTED 的事件迁移, 不能依赖未联网分支里的 esp_prov_ap_task()。 */
    if ((prov_active != 0U) && (prov_state == ESP_PROV_JOINING))
    {
        esp_prov_mark_connected();

        /* mark 过程中可能等待 DHCP 数秒; 后续节拍判断必须使用新 tick,
           否则旧 now 小于 prov_connected_tick, 无符号差值回绕会误判超时。 */
        now = HAL_GetTick();
    }

    /* 配网成功后暂时保留 AP, 让 App 有时间收到 WIFI_STATUS; 超时后切回纯 STA。 */
    if (prov_active != 0U)
    {
        esp_prov_connected_task(now);
    }

    /* ---------------- 已联网: 先打印 IP, 再确保 Server ---------------- */
    if (!net_ip_shown)
    {
        if ((now - net_last_step_tick) < ESP_NET_STEP_RETRY_MS)
        {
            return;
        }
        net_last_step_tick = now;

        if (esp_net_print_ip() == 0)
        {
            net_ip_shown = 1;
            net_last_step_tick = 0U;   /* 允许下一轮立即建 Server */
            esp_prov_notify_ip_ready();
        }
        return;
    }

    if (!tcp_server_up)
    {
        if ((now - net_last_step_tick) < ESP_NET_STEP_RETRY_MS)
        {
            return;
        }
        net_last_step_tick = now;

        if (esp_net_start_server() == HAL_OK)
        {
            tcp_server_up = 1U;
            net_last_info_tick = 0U;  /* 下一轮先让 URC/接收缓冲稳定, 再查询 */
        }
        return;
    }

    /* ---------------- Server 稳定运行后: 低速刷新 SSID/RSSI ----------------
       ESP_PollEvents() 已在本轮 NetTask 之前排空并解析接收缓冲; 查询响应中的
       URC/+IPD 也会被 ESP_SendAT_WaitResp() 同步喂给解析器。
       有 App TCP 客户端时暂停查询/天气等非紧急 AT 事务，优先保证屏幕和实时波形。 */
    if (tcp_server_up != 0U)
    {
        uint32_t now_info = HAL_GetTick();
        uint8_t tcp_client_active = ESP_TcpReady();
        uint8_t wx_busy = (wx_link_id >= 0) ? 1U : 0U;

        /* 天气 HTTP 分片事务进行中时, 不能让 SNTP/CWJAP? 插入新的 AT 事务,
           否则 ESP_RX_Flush/响应行交错会打断 +IPD 接收。 */
        if ((wx_busy == 0U) &&
            (prov_active == 0U) &&
            (tcp_client_active == 0U))
        {
            /* 首次联网自动校时一次；状态机内部只做短 AT 查询并自行结束。 */
            ESP_TimeSyncTask(now_info);
        }

        if ((wx_busy == 0U) &&
            (tcp_client_active == 0U) &&
            (net_last_info_tick == 0U ||
             (now_info - net_last_info_tick) >= ESP_NET_INFO_PERIOD_MS))
        {
            net_last_info_tick = now_info;
            (void)ESP_QueryLinkInfo(ESP_NET_INFO_TIMEOUT_MS);
        }

        /* 新天气事务仅在无 App 客户端时启动; 已经进行中的事务必须持续 pump
           到完成/清理, 不能因客户端中途接入而丢弃 wx_link_id。 */
        if ((prov_active == 0U) &&
            (wx_busy != 0U ||
             (tcp_client_active == 0U &&
              (now_info - net_last_wx_tick) >= net_wx_interval_ms)))
        {
            HAL_StatusTypeDef wx_result;

            wx_result = ESP_WeatherUpdate();
            if (wx_result == HAL_BUSY)
            {
                net_wx_interval_ms = 20U;
            }
            else
            {
                net_last_wx_tick = HAL_GetTick();
                net_wx_interval_ms = (wx_result == HAL_OK)
                                     ? ESP_WX_OK_PERIOD_MS
                                     : ESP_WX_RETRY_PERIOD_MS;
            }
        }
    }
}

uint8_t ESP_TcpServerUp(void)
{
    return tcp_server_up;
}

int ESP_TcpClientId(void)
{
    return (int)tcp_active_id;
}

uint8_t ESP_TcpReady(void)
{
    return (tcp_active_id >= 0) ? 1U : 0U;
}

HAL_StatusTypeDef ESP_TcpSend(const char *data, uint16_t len, uint32_t timeout_ms)
{
    int id;
    char cmd[32];
    static char chunk[160];   /* 接收块缓冲放 static, 降低调用栈峰值 */
    uint32_t start;

    if (data == NULL || len == 0U)
    {
        return HAL_ERROR;
    }

    /* 先把已到达的 URC 和 +IPD payload 解析进各自缓冲。
       不能调用 ESP_RX_Flush(): 那会丢弃尚未处理的 TCP 下行数据。 */
    ESP_PollEvents();

    if (tcp_active_id < 0 ||
        (tcp_link_mask & (uint8_t)(1U << tcp_active_id)) == 0U)
    {
        tcp_active_id = esp_first_link_id();
    }

    if (tcp_active_id < 0)
    {
        return HAL_ERROR;
    }
    id = (int)tcp_active_id;

    evt_prompt = 0U;
    evt_send_ok = 0U;
    evt_send_fail = 0U;

    snprintf(cmd, sizeof(cmd), "AT+CIPSEND=%d,%u", id, (unsigned)len);
    esp_write_raw(cmd, strlen(cmd));
    esp_write_raw("\r\n", 2);

    start = HAL_GetTick();

    /* 阶段 1: 等待 '>' 发送提示符 (期间继续解析 +IPD / CLOSED 等事件) */
    while ((HAL_GetTick() - start) < timeout_ms)
    {
        while (esp_rx_available() > 0)
        {
            int n = ESP_RX_Read(chunk, sizeof(chunk) - 1);
            if (n <= 0)
            {
                break;
            }
            esp_feed_input(chunk, n);
        }

        if (evt_prompt)
        {
            break;
        }
        if (evt_send_fail ||
            (tcp_link_mask & (uint8_t)(1U << id)) == 0U)
        {
            return HAL_ERROR;
        }
        HAL_Delay(1);
    }

    if (!evt_prompt)
    {
        return HAL_TIMEOUT;
    }

    /* 提示符阶段结束; 清掉可能残留的结果事件, 再发送实际 payload。
       JSON 末尾自带 '\n', 严格按 len 发送, 不追加字节。 */
    evt_send_ok = 0U;
    evt_send_fail = 0U;
    esp_write_raw(data, (size_t)len);

    /* 阶段 2: 等待 SEND OK / SEND FAIL / 客户端断开, 与上一阶段共用总超时 */
    while ((HAL_GetTick() - start) < timeout_ms)
    {
        while (esp_rx_available() > 0)
        {
            int n = ESP_RX_Read(chunk, sizeof(chunk) - 1);
            if (n <= 0)
            {
                break;
            }
            esp_feed_input(chunk, n);
        }

        if (evt_send_ok)
        {
            return HAL_OK;
        }
        if (evt_send_fail ||
            (tcp_link_mask & (uint8_t)(1U << id)) == 0U)
        {
            return HAL_ERROR;
        }
        HAL_Delay(1);
    }

    return HAL_TIMEOUT;
}
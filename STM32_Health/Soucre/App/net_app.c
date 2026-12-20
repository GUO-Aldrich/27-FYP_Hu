/**
 * @file    net_app.c
 * @brief   ESP8266 TCP 应用层协议实现
 *
 * 从 main.c 拆出的所有 Net* 函数, 包括:
 *   - NetRx_Poll / Net_OnTextLine / Net_OnBinaryFrame —— 下行解析
 *   - Net_ReplyProtocol / Net_LinkEventTask —— 协议握手回复
 *   - NetAppendJson —— 兼容 DebugWeb 的 JSON 行，随周期包合并发送
 *   - NetBuildEnvFrame / NetBuildVitalsFrame / NetBuildWaveFrame —— 帧组包
 *   - NetApp_FeedWave —— 波形样本入批，由 NetApp_Task 统一发送
 */
#include "net_app.h"
#include "app_config.h"
#include "esp8266.h"
#include "health_proto.h"
#include "dash_manager.h"
#include "max30102.h"
#include "rtc_ui.h"
#include "rtc_bare.h"
#include "fixed_util.h"
#include <stdio.h>
#include <string.h>

/* ---------- 下行接收状态 ---------- */
static char     net_line_buf[NET_LINE_BUF_SIZE];
static uint16_t net_line_len = 0U;
static uint8_t  net_line_truncated = 0U;
static uint32_t net_rx_lines = 0U;
static uint32_t net_rx_bytes = 0U;

static hp_parser_t net_proto_parser;
static uint8_t  net_text_line_pending = 0U;

/* ---------- 协议回复状态 ---------- */
static uint8_t  proto_reply_pending = 0U;
static uint8_t  proto_reply_type = 0U;
static uint8_t  proto_reply_seq = 0U;
static uint8_t  command_result_code = HP_ACK_OK;
static uint8_t  net_tx_seq = 0U;

/* ---------- WiFi 配网 ACK / 异步状态 ---------- */
static uint8_t  prov_ack_pending = 0U;
static uint8_t  prov_ack_seq = 0U;
static uint8_t  prov_ack_code = ESP_PROV_CODE_OK;
static uint32_t prov_last_event_id = 0U;

/* ---------- 波形组批缓冲 ---------- */
static uint32_t wave_tx_buf[NET_WAVE_BATCH];
static uint8_t  wave_tx_cnt = 0U;
static uint32_t wave_first_tick = 0U;

/* ---------- 多帧合并发送 / 失败退避 ---------- */
static uint8_t  net_tx_packet[NET_TX_PACKET_SIZE];
static uint16_t net_tx_packet_len = 0U;
static uint32_t net_tx_backoff_until = 0U;
static uint32_t report_last_tick = 0U;
static uint32_t json_last_tick = 0U;

/* ================================================================
 *  下行回调
 * ================================================================ */

static void Net_OnTextLine(const char *text, uint16_t len, void *user)
{
    uint16_t copy_len;

    (void)user;

    copy_len = (len < (uint16_t)(sizeof(net_line_buf) - 1U))
               ? len : (uint16_t)(sizeof(net_line_buf) - 1U);

    if (copy_len > 0U)
    {
        (void)memcpy(net_line_buf, text, copy_len);
    }
    net_line_buf[copy_len] = '\0';
    net_line_len = copy_len;
    net_line_truncated = (len > copy_len) ? 1U : 0U;

    net_rx_lines++;
    net_text_line_pending = 1U;

    if (net_line_truncated)
    {
        printf("[NET] TXT #%lu (%lu bytes total, truncated): %s\r\n",
               (unsigned long)net_rx_lines,
               (unsigned long)net_rx_bytes,
               net_line_buf);
    }
    else
    {
        printf("[NET] TXT #%lu (%lu bytes total): %s\r\n",
               (unsigned long)net_rx_lines,
               (unsigned long)net_rx_bytes,
               net_line_buf);
    }
}

/**
 * @brief 解析 0x21 配网负载并交给 ESP 驱动缓存
 * @note  格式: [ssid_len:1][ssid][pwd_len:1][pwd]；所有长度按 UTF-8 字节计。
 * @retval ESP_PROV_CODE_OK 或与 App 约定的错误码
 */
static uint8_t Net_HandleWifiProvision(const hp_frame_t *frame)
{
    const uint8_t *payload;
    uint16_t len;
    uint8_t ssid_len;
    uint8_t pwd_len_pos;
    uint8_t pwd_len;

    if (frame == 0 || frame->payload == 0)
    {
        return ESP_PROV_CODE_BAD_FORMAT;
    }

    len = frame->len;
    payload = frame->payload;

    /* 至少包含 SSID_LEN + 1 字节 SSID + PWD_LEN；密码长度字节允许为 0。 */
    if (len < 3U)
    {
        return ESP_PROV_CODE_BAD_FORMAT;
    }

    ssid_len = payload[0];
    if (ssid_len == 0U || ssid_len > 32U)
    {
        return ESP_PROV_CODE_SSID_INVALID;
    }

    pwd_len_pos = (uint8_t)(1U + ssid_len);
    if ((uint16_t)pwd_len_pos >= len)
    {
        return ESP_PROV_CODE_BAD_FORMAT;
    }

    pwd_len = payload[pwd_len_pos];
    if (pwd_len > 63U ||
        (pwd_len != 0U && pwd_len < 8U))
    {
        return ESP_PROV_CODE_PASSWORD_BAD;
    }

    /* 总长度必须严格等于 1 + SSID + 1 + PWD，防止多余字节或长度字段不一致。 */
    if ((uint16_t)(pwd_len_pos + 1U + pwd_len) != len)
    {
        return ESP_PROV_CODE_BAD_FORMAT;
    }

    return ESP_WifiProvisionRequest(&payload[1],
                                    ssid_len,
                                    &payload[pwd_len_pos + 1U],
                                    pwd_len);
}

/**
 * @brief 处理 TYPE_COMMAND(0x20) 的具体子命令
 * @note  当前支持 0x01 SET_TIME：
 *          [0x01][tz_minutes:int16 LE][unix_utc_seconds:uint32 LE]
 *        未知子命令保留旧行为，ACK result=0，避免影响已有调试命令。
 */
static uint8_t Net_HandleCommandFrame(const hp_frame_t *frame)
{
    const uint8_t *p;
    int16_t offset_minutes;
    uint32_t unix_utc;
    int32_t offset_seconds;
    uint8_t rtc_result;

    if ((frame == 0) || (frame->payload == 0) || (frame->len < 1U))
    {
        return HP_ACK_OK;
    }

    if (frame->payload[0] != HP_CMD_SET_TIME)
    {
        return HP_ACK_OK;
    }

    if (frame->len != HP_SET_TIME_LEN)
    {
        printf("[TIME] SET_TIME bad len=%u expected=%u\r\n",
               (unsigned)frame->len, (unsigned)HP_SET_TIME_LEN);
        return HP_ACK_BAD_FORMAT;
    }

    p = frame->payload;
    offset_minutes = (int16_t)((uint16_t)p[1] | ((uint16_t)p[2] << 8));
    unix_utc = (uint32_t)p[3] |
               ((uint32_t)p[4] << 8) |
               ((uint32_t)p[5] << 16) |
               ((uint32_t)p[6] << 24);

    /* UTC-12:00 ~ UTC+14:00，预留到 ±15h 也不会溢出 int32 秒。 */
    if ((offset_minutes < -900) || (offset_minutes > 900))
    {
        return HP_ACK_BAD_FORMAT;
    }

    offset_seconds = (int32_t)offset_minutes * 60;
    rtc_result = RTC_SetUnixTimeWithOffset(unix_utc, offset_seconds);

    if (rtc_result == RTC_SET_TIME_OK)
    {
        uint8_t y, mo, d, w, h, m, s;
        rtc_get_datetime_bare(&y, &mo, &d, &w, &h, &m, &s);
        printf("[TIME] manual set OK tz=%d min -> "
               "%04u-%02u-%02u %02u:%02u:%02u\r\n",
               (int)offset_minutes,
               (unsigned)(2000U + y), (unsigned)mo, (unsigned)d,
               (unsigned)h, (unsigned)m, (unsigned)s);
        return HP_ACK_OK;
    }

    printf("[TIME] manual set rejected rtc_code=%u\r\n",
           (unsigned)rtc_result);
    return (rtc_result == RTC_SET_TIME_OUT_OF_RANGE)
           ? HP_ACK_OUT_OF_RANGE : HP_ACK_BAD_FORMAT;
}

/** @brief ESP8266 首次 SNTP 成功后，把 UTC 时间按北京时间写入 RTC（只取一次）。 */
static void Net_ApplySntpTime(void)
{
    ESP_SntpTime_t utc;
    uint8_t result;

    if (ESP_TakeSntpTime(&utc) == 0U) return;

    result = RTC_SetUtcCalendarWithOffset(
        utc.year, utc.month, utc.day,
        utc.hour, utc.minute, utc.second,
        8 * 3600);   /* 北京时间 UTC+8，中国不实行夏令时 */

    if (result == RTC_SET_TIME_OK)
    {
        uint8_t y, mo, d, w, h, m, s;
        rtc_get_datetime_bare(&y, &mo, &d, &w, &h, &m, &s);
        printf("[TIME] SNTP Beijing time set: "
               "%04u-%02u-%02u %02u:%02u:%02u\r\n",
               (unsigned)(2000U + y), (unsigned)mo, (unsigned)d,
               (unsigned)h, (unsigned)m, (unsigned)s);
    }
    else
    {
        printf("[TIME] SNTP time rejected code=%u\r\n", (unsigned)result);
    }
}

static void Net_OnBinaryFrame(const hp_frame_t *frame, void *user)
{
    (void)user;

    printf("[NET] BIN type=0x%02X seq=%u len=%u\r\n",
           frame->type, (unsigned)frame->seq, (unsigned)frame->len);

    if (frame->type == HP_TYPE_COMMAND)
    {
        command_result_code = Net_HandleCommandFrame(frame);
    }

    if (frame->type == HP_TYPE_WIFI_PROV)
    {
        prov_ack_pending = 1U;
        prov_ack_seq = frame->seq;
        prov_ack_code = Net_HandleWifiProvision(frame);

        printf("[NET] WIFI_PROV seq=%u result=%u\r\n",
               (unsigned)frame->seq, (unsigned)prov_ack_code);
        return;
    }

    if ((frame->type == HP_TYPE_HELLO) ||
        (frame->type == HP_TYPE_PING) ||
        (frame->type == HP_TYPE_COMMAND))
    {
        proto_reply_pending = 1U;
        proto_reply_type = frame->type;
        proto_reply_seq = frame->seq;
    }
}

/* ================================================================
 *  下行读取
 * ================================================================ */

static uint8_t NetRx_Poll(void)
{
    uint8_t chunk[128];
    int n;
    uint8_t got_line;

    while ((n = ESP_TcpRead((char *)chunk, sizeof(chunk))) > 0)
    {
        net_rx_bytes += (uint32_t)n;

        HP_ParserFeedEx(&net_proto_parser,
                        chunk,
                        (uint16_t)n,
                        Net_OnBinaryFrame,
                        Net_OnTextLine,
                        0);
    }

    got_line = net_text_line_pending;
    net_text_line_pending = 0U;
    return got_line;
}

/* ================================================================
 *  合并发送缓冲
 * ================================================================ */

static uint8_t NetTx_BackoffActive(uint32_t now)
{
    /* 用有符号差值判断，可正确处理 tick 回绕。 */
    return ((net_tx_backoff_until != 0U) &&
            ((int32_t)(now - net_tx_backoff_until) < 0)) ? 1U : 0U;
}

static void NetTx_NoteFailure(uint32_t now)
{
    net_tx_backoff_until = now + NET_TX_BACKOFF_MS;
}

static void NetTx_DropPacket(void)
{
    net_tx_packet_len = 0U;
}

static void NetTx_ResetSession(void)
{
    net_tx_packet_len = 0U;
    net_tx_backoff_until = 0U;
    report_last_tick = 0U;
    json_last_tick = 0U;
    wave_tx_cnt = 0U;
    wave_first_tick = 0U;
}

/** @brief 把一帧协议数据追加到合并发送缓冲；空间不足返回 0。 */
static uint8_t NetTx_AppendFrame(uint8_t type,
                                 const uint8_t *payload,
                                 uint16_t payload_len)
{
    uint16_t frame_len;
    uint16_t capacity;

    if (net_tx_packet_len >= NET_TX_PACKET_SIZE)
    {
        return 0U;
    }

    capacity = (uint16_t)(NET_TX_PACKET_SIZE - net_tx_packet_len);
    frame_len = HP_BuildFrame(net_tx_packet + net_tx_packet_len,
                              capacity,
                              type,
                              net_tx_seq,
                              payload,
                              payload_len);
    if (frame_len == 0U)
    {
        return 0U;
    }

    net_tx_packet_len = (uint16_t)(net_tx_packet_len + frame_len);
    net_tx_seq++;
    return 1U;
}

/** @brief 追加 JSON 等文本字节（文本与二进制帧可在同一 TCP 段中混合）。 */
static uint8_t NetTx_AppendText(const char *text, uint16_t len)
{
    if ((text == 0) || (len == 0U))
    {
        return 0U;
    }

    if ((uint32_t)net_tx_packet_len + len > NET_TX_PACKET_SIZE)
    {
        return 0U;
    }

    (void)memcpy(net_tx_packet + net_tx_packet_len, text, len);
    net_tx_packet_len = (uint16_t)(net_tx_packet_len + len);
    return 1U;
}

/** @brief 一次 CIPSEND 发出缓冲中的所有帧，显著减少 AT 事务往返次数。 */
static HAL_StatusTypeDef NetTx_Flush(uint32_t now)
{
    HAL_StatusTypeDef status;
    uint16_t len = net_tx_packet_len;

    net_tx_packet_len = 0U;

    if (len == 0U)
    {
        return HAL_OK;
    }

    if (!ESP_TcpReady() || NetTx_BackoffActive(now))
    {
        return HAL_ERROR;
    }

    status = ESP_TcpSend((const char *)net_tx_packet, len,
                         NET_TX_TIMEOUT_MS);
    if (status != HAL_OK)
    {
        NetTx_NoteFailure(HAL_GetTick());
    }

    return status;
}

/* ================================================================
 *  协议回复
 * ================================================================ */

static void Net_ReplyProtocol(uint32_t now)
{
    uint8_t frame[HP_MAX_FRAME_LEN];
    uint8_t payload[2];
    uint16_t len = 0U;
    uint8_t request_type;
    uint8_t request_seq;

    if (!ESP_TcpReady() || NetTx_BackoffActive(now)) return;

    /* WiFi 配网请求使用专用 ACK 负载 [0x21, result_code]。 */
    if (prov_ack_pending != 0U)
    {
        uint8_t ack_seq = prov_ack_seq;
        uint8_t ack_code = prov_ack_code;
        HAL_StatusTypeDef status;

        payload[0] = HP_TYPE_WIFI_PROV;
        payload[1] = ack_code;
        len = HP_BuildFrame(frame, sizeof(frame),
                            HP_TYPE_ACK, ack_seq,
                            payload, sizeof(payload));

        if (len == 0U)
        {
            prov_ack_pending = 0U;
            return;
        }

        status = ESP_TcpSend((const char *)frame, len, NET_TX_TIMEOUT_MS);
        if (status == HAL_OK)
        {
            prov_ack_pending = 0U;
            net_tx_seq++;
        }
        else
        {
            NetTx_NoteFailure(now);
        }
        return;
    }

    if (proto_reply_pending == 0U) return;

    request_type = proto_reply_type;
    request_seq = proto_reply_seq;

    if (request_type == HP_TYPE_HELLO)
    {
        len = HP_BuildFrame(frame, sizeof(frame),
                            HP_TYPE_HELLO, request_seq,
                            (const uint8_t *)NET_DEVICE_NAME,
                            (uint16_t)(sizeof(NET_DEVICE_NAME) - 1U));
    }
    else if (request_type == HP_TYPE_PING)
    {
        len = HP_BuildFrame(frame, sizeof(frame),
                            HP_TYPE_PONG, request_seq, 0, 0U);
    }
    else
    {
        payload[0] = request_type;
        payload[1] = (request_type == HP_TYPE_COMMAND)
                    ? command_result_code : HP_ACK_OK;
        len = HP_BuildFrame(frame, sizeof(frame),
                            HP_TYPE_ACK, request_seq,
                            payload, sizeof(payload));
    }

    if (len == 0U)
    {
        proto_reply_pending = 0U;
        return;
    }

    if (ESP_TcpSend((const char *)frame, len, NET_TX_TIMEOUT_MS) == HAL_OK)
    {
        proto_reply_pending = 0U;
        net_tx_seq++;
    }
    else
    {
        /* 保留 pending，退避结束后重试一次；避免链路异常时连续阻塞 AT 通道。 */
        NetTx_NoteFailure(now);
    }
}

static void Net_LinkEventTask(uint32_t now)
{
    static uint8_t was_ready = 0U;
    uint8_t ready = ESP_TcpReady();
    uint8_t frame[HP_MAX_FRAME_LEN];
    uint16_t len;

    if (ready && !was_ready)
    {
        /* 新客户端接入后重新开放本连接的首帧遥测，不等旧连接留下的节流时间。 */
        NetTx_ResetSession();

        len = HP_BuildFrame(frame, sizeof(frame),
                            HP_TYPE_HELLO, net_tx_seq,
                            (const uint8_t *)NET_DEVICE_NAME,
                            (uint16_t)(sizeof(NET_DEVICE_NAME) - 1U));

        if (len > 0U)
        {
            if (ESP_TcpSend((const char *)frame, len,
                            NET_TX_TIMEOUT_MS) == HAL_OK)
            {
                net_tx_seq++;
            }
            else
            {
                NetTx_NoteFailure(now);
            }
        }
    }

    was_ready = ready;
}

/**
 * @brief 将 ESP 配网状态机的新事件通过 TYPE_WIFI_STATUS(0x22) 异步上报
 * @note  负载: [state(1=连接中,2=成功,3=失败)] [code] [可选 IPv4 4B]。
 *        TCP 尚未就绪或发送失败时不推进 event id, 客户端重连后可补收最终状态。
 */
static void Net_WifiStatusTask(uint32_t now)
{
    uint32_t event_id;
    uint8_t esp_state;
    uint8_t payload[6];
    uint8_t payload_len = 2U;
    uint8_t frame[HP_MAX_FRAME_LEN];
    uint16_t frame_len;
    uint8_t ip[4];

    if (!ESP_TcpReady() || NetTx_BackoffActive(now)) return;

    event_id = ESP_ProvisionGetEventId();
    if (event_id == prov_last_event_id) return;

    esp_state = ESP_ProvisionGetState();

    if (esp_state == ESP_PROV_JOINING)
    {
        payload[0] = 1U;
    }
    else if (esp_state == ESP_PROV_CONNECTED)
    {
        payload[0] = 2U;
    }
    else if (esp_state == ESP_PROV_FAILED)
    {
        payload[0] = 3U;
    }
    else
    {
        /* AP_READY/IDLE 不是 App 约定的终态/连接态; 记录事件序号避免重复查询。 */
        prov_last_event_id = event_id;
        return;
    }

    payload[1] = ESP_ProvisionGetCode();

    if (payload[0] == 2U && ESP_ProvisionGetIpBytes(ip) != 0U)
    {
        payload[2] = ip[0];
        payload[3] = ip[1];
        payload[4] = ip[2];
        payload[5] = ip[3];
        payload_len = 6U;
    }

    frame_len = HP_BuildFrame(frame, sizeof(frame),
                              HP_TYPE_WIFI_STATUS, net_tx_seq,
                              payload, payload_len);
    if (frame_len == 0U) return;

    if (ESP_TcpSend((const char *)frame, frame_len,
                    NET_TX_TIMEOUT_MS) == HAL_OK)
    {
        net_tx_seq++;
        prov_last_event_id = event_id;
    }
    else
    {
        NetTx_NoteFailure(now);
    }
}

/* ================================================================
 *  二进制帧上报
 * ================================================================ */

static uint8_t NetBuildEnvFrame(const Dash_SensorData_t *data)
{
    uint8_t payload[5];
    int32_t temp100;
    int32_t hum100;
    uint16_t raw;
    uint8_t valid;

    if (data == 0) return 0U;

    temp100 = (int32_t)(data->env_temp * 100.0f +
                        ((data->env_temp >= 0.0f) ? 0.5f : -0.5f));
    hum100 = (int32_t)(data->humidity * 100.0f + 0.5f);

    if (temp100 < -32768) temp100 = -32768;
    if (temp100 > 32767)  temp100 = 32767;
    if (hum100 < 0)       hum100 = 0;
    if (hum100 > 10000)   hum100 = 10000;

    valid = ((data->env_temp > -40.0f) &&
             (data->env_temp < 85.0f) &&
             (data->humidity >= 0.0f) &&
             (data->humidity <= 100.0f)) ? 1U : 0U;

    raw = (uint16_t)((int16_t)temp100);
    payload[0] = valid;
    payload[1] = (uint8_t)(raw & 0xFFU);
    payload[2] = (uint8_t)((raw >> 8) & 0xFFU);

    raw = (uint16_t)hum100;
    payload[3] = (uint8_t)(raw & 0xFFU);
    payload[4] = (uint8_t)((raw >> 8) & 0xFFU);

    return NetTx_AppendFrame(HP_TYPE_ENV_DATA, payload, sizeof(payload));
}

static uint8_t NetBuildVitalsFrame(const Dash_SensorData_t *data,
                                  uint8_t contact)
{
    uint8_t payload[7];
    int32_t hr100;
    int32_t spo2_100;
    int32_t body100;
    uint16_t raw;
    uint8_t status = 0U;

    if (data == 0) return 0U;

    if (data->sensor_valid) status |= 0x01U;
    if (data->body_valid)   status |= 0x02U;
    if (contact)            status |= 0x04U;

    hr100 = (int32_t)(data->bpm * 100.0f + 0.5f);
    spo2_100 = (int32_t)(data->spo2 * 100.0f + 0.5f);
    body100 = (int32_t)(data->body_temp * 100.0f +
                        ((data->body_temp >= 0.0f) ? 0.5f : -0.5f));

    if (hr100 < 0) hr100 = 0;
    if (hr100 > 65535) hr100 = 65535;
    if (spo2_100 < 0) spo2_100 = 0;
    if (spo2_100 > 65535) spo2_100 = 65535;
    if (body100 < -32768) body100 = -32768;
    if (body100 > 32767) body100 = 32767;

    payload[0] = status;

    raw = (uint16_t)hr100;
    payload[1] = (uint8_t)(raw & 0xFFU);
    payload[2] = (uint8_t)((raw >> 8) & 0xFFU);

    raw = (uint16_t)spo2_100;
    payload[3] = (uint8_t)(raw & 0xFFU);
    payload[4] = (uint8_t)((raw >> 8) & 0xFFU);

    raw = (uint16_t)((int16_t)body100);
    payload[5] = (uint8_t)(raw & 0xFFU);
    payload[6] = (uint8_t)((raw >> 8) & 0xFFU);

    return NetTx_AppendFrame(HP_TYPE_VITALS_DATA, payload, sizeof(payload));
}

/**
 * @brief 到打包节拍后，把缓存的 IR 样本作为一帧 WAVE 追加到发送包。
 * @note  本函数运行在主循环 NetApp_Task 中，不在 50Hz 采样回调里直接操作 AT 通道，
 *        避免一次 CIPSEND 阻塞采样/UI 循环。
 */
static void NetBuildWaveFrame(uint32_t now, uint8_t contact)
{
    static uint8_t payload[4U + NET_WAVE_BATCH * 4U];
    uint8_t i;
    uint16_t pos = 0U;

    if ((!contact) || (wave_tx_cnt == 0U))
    {
        wave_tx_cnt = 0U;
        wave_first_tick = 0U;
        return;
    }

    if ((wave_tx_cnt < NET_WAVE_BATCH) &&
        ((now - wave_first_tick) < NET_WAVE_FLUSH_MS))
    {
        return;
    }

    payload[pos++] = 0U;   /* 通道 0 */
    payload[pos++] = 1U;   /* 格式 1 = int32 little-endian */
    payload[pos++] = 50U;  /* 50 Hz 采样率低字节 */
    payload[pos++] = 0U;   /* 采样率高字节 */

    for (i = 0U; i < wave_tx_cnt; i++)
    {
        uint32_t value = wave_tx_buf[i];
        payload[pos++] = (uint8_t)(value & 0xFFU);
        payload[pos++] = (uint8_t)((value >> 8) & 0xFFU);
        payload[pos++] = (uint8_t)((value >> 16) & 0xFFU);
        payload[pos++] = (uint8_t)((value >> 24) & 0xFFU);
    }

    if (NetTx_AppendFrame(HP_TYPE_WAVE_DATA, payload, pos) != 0U)
    {
        wave_tx_cnt = 0U;
        wave_first_tick = 0U;
    }
}

void NetApp_FeedWave(uint32_t ir_value)
{
    /* 未连接或手指离开时不积累波形，避免恢复连接后发送旧数据。 */
    if (!ESP_TcpReady() || !MAX30102_IsContact())
    {
        wave_tx_cnt = 0U;
        wave_first_tick = 0U;
        return;
    }

    /* 正常情况下 NetApp_Task 会在满批后尽快取走；这里仅做兜底防越界。 */
    if (wave_tx_cnt >= NET_WAVE_BATCH)
    {
        wave_tx_cnt = 0U;
        wave_first_tick = HAL_GetTick();
    }

    if (wave_tx_cnt == 0U)
    {
        wave_first_tick = HAL_GetTick();
    }

    wave_tx_buf[wave_tx_cnt++] = ir_value;
}

/* ================================================================
 *  JSON 行兼容推送 (DebugWeb / 旧 App)
 * ================================================================ */

static uint8_t NetAppendJson(const Dash_SensorData_t *data,
                             uint8_t contact,
                             uint8_t immediate)
{
    static char json[NET_JSON_BUF_SIZE];
    char hr_text[12];
    char spo2_text[12];
    char env_text[12];
    char hum_text[12];
    char body_text[12];
    int len;

    if (data == NULL) return 0U;

    (void)fx_format_float(hr_text, sizeof(hr_text), data->bpm, 0U);
    (void)fx_format_float(spo2_text, sizeof(spo2_text), data->spo2, 0U);
    (void)fx_format_float(env_text, sizeof(env_text), data->env_temp, 1U);
    (void)fx_format_float(hum_text, sizeof(hum_text), data->humidity, 1U);
    (void)fx_format_float(body_text, sizeof(body_text), data->body_temp, 1U);

    if (immediate && net_rx_lines > 0U)
    {
        len = snprintf(json, sizeof(json),
            "{\"hr\":%s,\"spo2\":%s,\"env_temp\":%s,"
            "\"humidity\":%s,\"body_temp\":%s,\"body_valid\":%u,"
            "\"contact\":%u,\"valid\":%u,"
            "\"rx_seq\":%lu,\"rx_bytes\":%lu}\n",
            hr_text, spo2_text, env_text, hum_text, body_text,
            data->body_valid ? 1U : 0U,
            contact, data->sensor_valid ? 1U : 0U,
            (unsigned long)net_rx_lines,
            (unsigned long)net_rx_bytes);
    }
    else
    {
        len = snprintf(json, sizeof(json),
            "{\"hr\":%s,\"spo2\":%s,\"env_temp\":%s,"
            "\"humidity\":%s,\"body_temp\":%s,\"body_valid\":%u,"
            "\"contact\":%u,\"valid\":%u}\n",
            hr_text, spo2_text, env_text, hum_text, body_text,
            data->body_valid ? 1U : 0U,
            contact, data->sensor_valid ? 1U : 0U);
    }

    if (len <= 0 || (size_t)len >= sizeof(json)) return 0U;

    return NetTx_AppendText(json, (uint16_t)len);
}

/* ================================================================
 *  公开接口
 * ================================================================ */

void NetApp_Init(void)
{
    HP_ParserInit(&net_proto_parser);

    net_line_len = 0U;
    net_line_truncated = 0U;
    net_rx_lines = 0U;
    net_rx_bytes = 0U;
    net_text_line_pending = 0U;

    proto_reply_pending = 0U;
    proto_reply_type = 0U;
    proto_reply_seq = 0U;
    net_tx_seq = 0U;

    prov_ack_pending = 0U;
    prov_ack_seq = 0U;
    prov_ack_code = ESP_PROV_CODE_OK;
    prov_last_event_id = ESP_ProvisionGetEventId();
    command_result_code = HP_ACK_OK;

    NetTx_ResetSession();
}

void NetApp_Task(uint32_t now)
{
    uint8_t rx_line_ready;
    uint8_t contact;
    uint8_t telemetry_due;
    uint8_t json_due;
    uint8_t env_ok = 0U;
    uint8_t vitals_ok = 0U;
    Dash_SensorData_t *data;

    Net_LinkEventTask(now);

    rx_line_ready = NetRx_Poll();

    Net_ReplyProtocol(now);
    Net_WifiStatusTask(now);
    Net_ApplySntpTime();

    /* 链路异常时丢弃周期波形/遥测，不在主循环里反复等待 2s AT 超时。 */
    if (!ESP_TcpReady() || NetTx_BackoffActive(now))
    {
        NetTx_DropPacket();
        wave_tx_cnt = 0U;
        wave_first_tick = 0U;
        return;
    }

    data = DashMgr_GetData();
    contact = MAX30102_IsContact() ? 1U : 0U;

    telemetry_due = ((report_last_tick == 0U) ||
                     ((now - report_last_tick) >= NET_TELEMETRY_PERIOD_MS))
                    ? 1U : 0U;
    json_due = (rx_line_ready ||
                (json_last_tick == 0U) ||
                ((now - json_last_tick) >= NET_JSON_PERIOD_MS))
               ? 1U : 0U;

    NetTx_DropPacket();

    /* ENV + VITALS 是两个协议帧，但合并到同一次 CIPSEND 事务中。 */
    if ((data != NULL) && (telemetry_due != 0U))
    {
        env_ok = NetBuildEnvFrame(data);
        vitals_ok = NetBuildVitalsFrame(data, contact);

        if ((env_ok != 0U) && (vitals_ok != 0U))
        {
            report_last_tick = now;
        }
    }

    /* JSON 与二进制帧可在同一个 TCP 段内共存，DebugWeb / 旧端仍可解析。 */
    if ((data != NULL) && (json_due != 0U))
    {
        if (NetAppendJson(data, contact, rx_line_ready) != 0U)
        {
            json_last_tick = now;
        }
    }

    NetBuildWaveFrame(now, contact);

    if (net_tx_packet_len > 0U)
    {
        (void)NetTx_Flush(now);
    }
}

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
#include "usart.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* ========================== 全局状态 ========================== */

static ESP_RingBuf_t esp_rx;          /**< USART2 接收环形缓冲 */
static uint8_t       esp_rx_byte;     /**< HAL 单字节接收目标 (ISR 与主循环共享) */
static volatile uint8_t wifi_state = ESP_WIFI_OFF;
static char urc_line[128];            /**< URC 跨行拼接缓冲 (仅主循环访问) */
static size_t urc_len = 0;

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

/* ESP_TcpSend 事务事件锁存: 由 URC/文本解析器置位, 发送流程自行清零 */
static uint8_t evt_prompt = 0;        /**< 收到 CIPSEND 的 '>' 提示符 */
static uint8_t evt_send_ok = 0;       /**< 收到 SEND OK */
static uint8_t evt_send_fail = 0;     /**< 收到 SEND FAIL / ERROR / 链路关闭 */

/* ---------------- 自动联网状态机节拍 ---------------- */
#define ESP_NET_BOOT_WAIT_MS    2000U  /**< 上电后等待模块启动 */
#define ESP_NET_JOIN_RETRY_MS   10000U /**< 一次联网尝试结束后的重试间隔 */
#define ESP_NET_STEP_RETRY_MS   3000U  /**< 查询 IP / 建服失败后的重试间隔 */

static uint8_t  net_started = 0;
static uint8_t  net_ip_shown = 0;
static uint8_t  net_hint_shown = 0;
static uint32_t net_boot_tick = 0;
static uint32_t net_last_join_tick = 0;
static uint32_t net_last_step_tick = 0;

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
}

uint8_t ESP_GetWifiState(void)
{
    return wifi_state;
}

void ESP_SetWifiState(uint8_t state)
{
    if (state <= ESP_WIFI_CONNECTED)
    {
        /* 只要不再是已连接拿到 IP 的状态, 原有 TCP Server/客户端必然失效 */
        if (state != ESP_WIFI_CONNECTED)
        {
            esp_reset_links();
        }
        wifi_state = state;
    }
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

/** @brief 解析一行 ESP8266 主动上报的 URC */
static void esp_handle_urc_line(const char *line)
{
    int link_id;

    /* TCP 客户端接入/断开 (如 "0,CONNECT" / "0,CLOSED"), 优先于 WiFi 事件判断 */
    link_id = esp_parse_link_urc(line, "CONNECT");
    if (link_id >= 0)
    {
        tcp_link_mask |= (uint8_t)(1U << link_id);
        tcp_active_id = (int8_t)link_id;   /* 总是推送给最近接入的客户端 */
        printf("[NET] App connected (link %d)\r\n", link_id);
        return;
    }

    link_id = esp_parse_link_urc(line, "CLOSED");
    if (link_id >= 0)
    {
        tcp_link_mask &= (uint8_t)~(1U << link_id);
        if (tcp_active_id == link_id)
        {
            tcp_active_id = esp_first_link_id();
        }
        printf("[NET] App disconnected (link %d)\r\n", link_id);
        return;
    }

    /* CIPSEND 事务结果 (payload 已在 +IPD 透传阶段被隔离, 不会误匹配) */
    if (strstr(line, "SEND OK") != NULL)
    {
        evt_send_ok = 1U;
    }
    if (strstr(line, "SEND FAIL") != NULL ||
        strstr(line, "SEND ERROR") != NULL ||
        strstr(line, "ERROR") != NULL)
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
    for (i = 0; i < len; i++)
    {
        char c = data[i];

        /* -------- +IPD 数据体: 不做行拆分/关键字匹配, 原样送入 TCP 缓冲 -------- */
        if (ipd_active)
        {
            tcp_rx_push(c);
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
                /* 数据来自哪个客户端, 后续就把它作为回复目标 */
                tcp_active_id = (int8_t)link_id;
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

/** @brief 入队一个字节 (ISR 调用, 满时覆盖未读数据) */
static inline void esp_rx_push(uint8_t b)
{
    esp_rx.buf[esp_rx.head] = b;
    esp_rx.head = (esp_rx.head + 1) % ESP_RX_BUF_SIZE;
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
    esp_rx.head = 0;
    esp_rx.tail = 0;
    urc_len = 0U;

    tcp_rx_head = 0U;
    tcp_rx_tail = 0U;
    ipd_active = 0U;
    ipd_remain = 0U;
    ipd_link = -1;

    evt_prompt = 0U;
    evt_send_ok = 0U;
    evt_send_fail = 0U;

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

    ipd_active = 0;
    ipd_remain = 0;
    ipd_link = -1;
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
 * @brief  发送 AT 指令并轮询响应, 命中 OK/ERROR 立即返回 (不捕获内容)
 * @note   每轮读空缓冲, 扫描 "OK"/"ERROR"; 未命中则 HAL_Delay(10) 后继续, 直到超时
 */
HAL_StatusTypeDef ESP_SendAT(const char *cmd, uint32_t timeout_ms)
{
    ESP_RX_Flush();
    esp_write_raw(cmd, strlen(cmd));
    esp_write_raw("\r\n", 2);

    uint32_t start = HAL_GetTick();
    char line[256];

    while (HAL_GetTick() - start < timeout_ms)
    {
        while (esp_rx_available() > 0)
        {
            int n = ESP_RX_Read(line, sizeof(line) - 1);
            if (n <= 0) break;
            line[n] = '\0';

            /* 先解析可能与响应同包到达的异步 URC, 再判断 OK/ERROR */
            esp_feed_input(line, n);

            if (strstr(line, "OK"))    return HAL_OK;
            if (strstr(line, "ERROR")) return HAL_ERROR;
        }
        HAL_Delay(10);
    }
    return HAL_TIMEOUT;
}

/**
 * @brief  发送 AT 指令, 把响应累积进 resp_buf, 并等待 expect 子串出现
 * @note   resp_buf 累积受 resp_len 限制 (留 1 字节给 '\0'); expect 为 NULL 时
 *         仅在超时或命中 ERROR 时结束
 */
HAL_StatusTypeDef ESP_SendAT_WaitResp(const char *cmd,
                                      const char *expect,
                                      char *resp_buf, size_t resp_len,
                                      uint32_t timeout_ms)
{
    ESP_RX_Flush();
    if (cmd)
    {
        esp_write_raw(cmd, strlen(cmd));
        esp_write_raw("\r\n", 2);
    }

    uint32_t start = HAL_GetTick();
    size_t resp_pos = 0;
    char line[256];

    while (HAL_GetTick() - start < timeout_ms)
    {
        while (esp_rx_available() > 0)
        {
            int n = ESP_RX_Read(line, sizeof(line) - 1);
            if (n <= 0) break;
            line[n] = '\0';

            /* 同步解析同包到达的 URC (如 WIFI GOT IP / 0,CLOSED) */
            esp_feed_input(line, n);

            /* 累积到输出缓冲 (不越界, 留 '\0' 位) */
            if (resp_buf && resp_pos + (size_t)n < resp_len - 1)
            {
                memcpy(resp_buf + resp_pos, line, (size_t)n);
                resp_pos += (size_t)n;
                resp_buf[resp_pos] = '\0';
            }

            if (expect && strstr(line, expect)) return HAL_OK;
            if (strstr(line, "ERROR"))          return HAL_ERROR;
        }
        HAL_Delay(10);
    }
    return HAL_TIMEOUT;
}

/**
 * @brief  发送 AT 指令并把响应实时 printf 出来, 直到 OK/ERROR 或超时
 * @note   命令层最常用的封装: 与 ESP_SendAT 的区别是会把响应打印到控制台;
 *         命中 OK/ERROR 后再排空 ~200ms 尾部即提前返回, 不必等满 timeout
 */
HAL_StatusTypeDef ESP_ExecAndPrint(const char *cmd, uint32_t timeout_ms)
{
    ESP_RX_Flush();
    if (cmd) ESP_Printf("%s\r\n", cmd);

    char line[256];
    uint32_t start = HAL_GetTick();
    uint32_t done_tick = 0;          /* 命中 OK/ERROR 的时刻 */
    HAL_StatusTypeDef final = HAL_TIMEOUT;

    while (HAL_GetTick() - start < timeout_ms)
    {
        while (esp_rx_available() > 0)
        {
            int n = ESP_RX_Read(line, sizeof(line) - 1);
            if (n <= 0) break;
            line[n] = '\0';
            printf("%s", line);

            /* 命令执行期间到达的链路/WiFi URC 同样需要更新状态 */
            esp_feed_input(line, n);

            if (strstr(line, "OK"))    { final = HAL_OK;    done_tick = HAL_GetTick(); }
            if (strstr(line, "ERROR")) { final = HAL_ERROR; done_tick = HAL_GetTick(); }
        }

        /* 命中终止符后排空尾部一小段时间, 然后提前结束 */
        if (done_tick != 0 && (HAL_GetTick() - done_tick) > 200) break;
        HAL_Delay(20);
    }
    return final;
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

    printf("\r\n");
    printf("[NET] ===================================================\r\n");
    printf("[NET] WiFi ready. ESP8266 IP: %s, TCP port: %u\r\n",
           ip, (unsigned)ESP_TCP_PORT);
    printf("[NET] Phone must join the same hotspot, enter this IP in App.\r\n");
    printf("[NET] ===================================================\r\n\r\n");
    return 0;
}

/**
 * @brief 执行一轮联网尝试: AT 探活 -> STA 模式 -> 状态同步/连接热点
 * @note   仅在未连接状态下由 ESP_NetTask 按重试节拍调用
 */
static void esp_net_join(void)
{
    char cmd[128];   /* SSID(32) + 密码(63) + 指令包装, 最坏约 108 字节 */

    /* 探活: 模块可能刚上电或仍在启动, 无响应则等下一轮 */
    if (ESP_SendAT("AT", 1500U) != HAL_OK)
    {
        printf("[NET] ESP8266 no AT response, check wiring/baud; retry later\r\n");
        ESP_SetWifiState(ESP_WIFI_OFF);
        return;
    }

    /* 关回显: 避免 SSID/密码文本中恰好出现 "OK"/"ERROR" 造成误判 */
    (void)ESP_SendAT("ATE0", 1000U);

    /* 纯 STA 终端模式: ESP8266 不再自建热点, 手机无需切换 WiFi */
    if (ESP_SendAT("AT+CWMODE=1", 2000U) != HAL_OK)
    {
        printf("[NET] set STA mode failed, retry later\r\n");
        return;
    }

    /* 先同步状态: 模块可能已用 Flash 中保存的热点凭据自动回连 */
    if (ESP_RefreshWifiState(2500U) == HAL_OK &&
        wifi_state == ESP_WIFI_CONNECTED)
    {
        return;
    }

    if (ESP_WIFI_SSID[0] == '\0')
    {
        if (!net_hint_shown)
        {
            net_hint_shown = 1;
            printf("[NET] ESP_WIFI_SSID empty. Join once in shell:\r\n");
            printf("      esp8266 connect \"<hotspot>\" \"<password>\"\r\n");
            printf("      Module saves it to Flash and auto-joins later.\r\n");
        }
        return;
    }

    snprintf(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"",
             ESP_WIFI_SSID, ESP_WIFI_PASSWORD);

    printf("[NET] connecting to \"%s\" (up to 20s)...\r\n", ESP_WIFI_SSID);
    HAL_StatusTypeDef ret = ESP_ExecAndPrint(cmd, 20000U);

    if (ret == HAL_OK)
    {
        ESP_SetWifiState(ESP_WIFI_CONNECTED);
        printf("[NET] WiFi connected\r\n");
    }
    else if (ret == HAL_ERROR)
    {
        ESP_SetWifiState(ESP_WIFI_OFF);
        printf("[NET] join rejected: check SSID/password and 2.4GHz band\r\n");
    }
    else
    {
        /* 超时不立即判死: 慢热点可能稍后才上报 GOT IP, URC/状态查询会继续更新 */
        ESP_SetWifiState(ESP_WIFI_CONNECTING);
        printf("[NET] join no final result yet, will resync later\r\n");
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

    /* CIPSERVER 要求先开启多连接模式; 若已有连接导致 ERROR, 继续尝试清理 */
    (void)ESP_SendAT("AT+CIPMUX=1", 2000U);

    /* 关闭所有旧连接和旧 Server; 本不存在时模块回 ERROR 属于正常情况 */
    (void)ESP_SendAT("AT+CIPCLOSE=5", 1500U);   /* 部分固件用 id=5 表示全部连接 */
    (void)ESP_SendAT("AT+CIPSERVER=0", 1500U);
    /* 允许多个客户端占位, 避免手机快速重连时旧连接占满唯一席位; 旧固件不支持则忽略 */
    (void)ESP_SendAT("AT+CIPSERVERMAXCONN=5", 1500U);
    HAL_Delay(300);

    snprintf(cmd, sizeof(cmd), "AT+CIPSERVER=1,%u", (unsigned)ESP_TCP_PORT);
    HAL_StatusTypeDef ret = ESP_SendAT(cmd, 3000U);
    if (ret != HAL_OK)
    {
        printf("[NET] TCP server start failed, will retry\r\n");
        return ret;
    }

    printf("[NET] TCP server listening on port %u, waiting for App...\r\n",
           (unsigned)ESP_TCP_PORT);
    return HAL_OK;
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
        return;
    }

    /* ---------------- 未联网: 按间隔尝试连接 ---------------- */
    if (wifi_state != ESP_WIFI_CONNECTED)
    {
        net_ip_shown = 0;

        if ((now - net_boot_tick) < ESP_NET_BOOT_WAIT_MS)
        {
            return;
        }
        if ((now - net_last_join_tick) < ESP_NET_JOIN_RETRY_MS)
        {
            return;
        }

        esp_net_join();
        /* 间隔从本轮尝试结束后重新计时, 避免长超时刚返回又立刻重试 */
        net_last_join_tick = HAL_GetTick();
        return;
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
        HAL_Delay(2);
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
        HAL_Delay(2);
    }

    return HAL_TIMEOUT;
}
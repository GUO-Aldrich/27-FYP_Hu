/**
 * @file    esp8266.h
 * @brief   ESP8266 WiFi 模块驱动接口 (USART2, AT 指令集)
 *
 * 通信模型:
 *   - STM32 通过 USART2 与 ESP8266 收发 AT 指令 (波特率由 CubeMX 配置);
 *   - 接收采用 "单字节中断 + 环形缓冲": ISR 只负责入队, 主循环出队解析,
 *     因此无需关中断即可安全并发;
 *   - 发送为阻塞式 HAL_UART_Transmit, 适合 AT 指令这种短包场景.
 *
 * 并发说明:
 *   esp_rx.head 仅在 ISR 中写, esp_rx.tail 仅在主循环中写, 各自 volatile;
 *   缓冲保留 1 个空槽, 满时丢弃最新字节并累加 ESP_GetRxDropCount(),
 *   调用方应及时消费缓冲.
 */
#ifndef __ESP8266_H
#define __ESP8266_H

#include "main.h"
#include <stdint.h>
#include <stddef.h>

/* 环形接收缓冲 / 格式化发送缓冲的大小 */
#define ESP_TX_BUF_SIZE  512
#define ESP_RX_BUF_SIZE  512

/* ====================== 热点与数据上报配置 ======================
 * 让 ESP8266 以 STA(终端)模式连接手机热点或家用路由器, 手机 App 与设备
 * 处于同一热点/局域网后, 直接填写模块获取到的 IP 即可建立 TCP 连接。
 *
 * 配置方式二选一:
 *   1. 把下面两个宏改成实际热点名称/密码后重新编译烧录, 上电自动连网;
 *   2. 保持 "" 也可以: 先用串口 shell 执行一次
 *        esp8266 connect "热点名" "密码"
 *      ESP8266 的 AT 固件会把凭据保存在 Flash, 以后上电自动回连,
 *      STM32 检测到联网后会自动建立 TCP Server。
 *
 * 注意: ESP8266 仅支持 2.4GHz WiFi; 名称/密码尽量只用英文和数字,
 *       不要包含双引号、反斜杠、逗号或中文 (AT 字符串转义限制)。
 */
#ifndef ESP_WIFI_SSID
#define ESP_WIFI_SSID        ""
#endif

#ifndef ESP_WIFI_PASSWORD
#define ESP_WIFI_PASSWORD    ""
#endif

#define ESP_TCP_PORT         8080U   /**< TCP Server 监听端口 (与 App 默认端口一致) */
#define ESP_JSON_PERIOD_MS   2000U   /**< 旧配置保留；应用层实际周期见 app_config.h */

/** 接收环形缓冲 (单生产者: ISR; 单消费者: 主循环) */
typedef struct {
    uint8_t  buf[ESP_RX_BUF_SIZE];
    volatile uint16_t head;   /**< 写指针, 仅 ISR 推进 */
    volatile uint16_t tail;   /**< 读指针, 仅主循环推进 */
} ESP_RingBuf_t;

/* ---------------- WiFi 连接状态 ---------------- */
typedef enum {
    ESP_WIFI_OFF = 0,         /**< 未连接 / 断开 */
    ESP_WIFI_CONNECTING = 1,  /**< 正在连接 / 已关联但尚未拿到 IP */
    ESP_WIFI_CONNECTED = 2    /**< 已连接并拿到 IP */
} ESP_WiFiState_t;

uint8_t ESP_GetWifiState(void);
void ESP_SetWifiState(uint8_t state);

/**
 * @brief  获取当前 STA 接口 IP 地址字符串
 * @param  out      输出缓冲, 末尾自动补 '\0'
 * @param  out_len  缓冲容量 (建议 >= 16)
 * @retval 已写入的字符数; 未联网/尚未拿到 IP 时返回 0 并写入 "0.0.0.0"
 */
int ESP_GetIpAddress(char *out, size_t out_len);

#define ESP_SSID_MAX_LEN     32U  /**< 802.11 SSID 最大长度 */
#define ESP_PASSWORD_MAX_LEN 63U  /**< WPA/WPA2 密码最大长度 */
#define ESP_RSSI_INVALID     0    /**< RSSI 尚未获取/当前无效; 真实 dBm 为负数 */
#define ESP_CHANNEL_INVALID  0    /**< 信道尚未获取/当前无效 */

/* ---------------- SoftAP 配网参数与结果码 ----------------
 * 与 Android 端 HealthProtocol 的 WIFI_CODE_* / WIFI_STATE_* 保持一致。
 * 配网热点固定为 HM-SETUP / 12345678, 网关默认为 192.168.4.1。
 */
#define ESP_PROV_AP_SSID      "HM-SETUP"
#define ESP_PROV_AP_PASSWORD  "12345678"
#define ESP_PROV_AP_CHANNEL   6U
#define ESP_PROV_AP_IPV4      "192.168.4.1"
#define ESP_PROV_TCP_PORT     ESP_TCP_PORT

#define ESP_PROV_CODE_OK              0U
#define ESP_PROV_CODE_BAD_FORMAT      1U
#define ESP_PROV_CODE_SSID_INVALID    2U
#define ESP_PROV_CODE_PASSWORD_BAD    3U
#define ESP_PROV_CODE_NOT_READY       4U
#define ESP_PROV_CODE_TIMEOUT         5U
#define ESP_PROV_CODE_AUTH_FAILED     6U
#define ESP_PROV_CODE_AP_NOT_FOUND    7U
#define ESP_PROV_CODE_AT_ERROR        8U
#define ESP_PROV_CODE_SAVE_FAILED     9U
#define ESP_PROV_CODE_NO_INTERNET     10U /**< 已关联 WiFi, 但外网 TCP 探测失败 */
#define ESP_PROV_CODE_UNKNOWN         127U

/* ---------------- 外网连通性状态 ---------------- */
#define ESP_INET_UNKNOWN              0U /**< 尚未完成首次探测 */
#define ESP_INET_OK                   1U /**< 最近一次外网 TCP 探测成功 */
#define ESP_INET_FAIL                 2U /**< 最近一次外网 TCP 探测失败 */

typedef enum {
    ESP_PROV_IDLE = 0,        /**< 尚未进入配网会话 */
    ESP_PROV_AP_READY = 1,    /**< SoftAP 已建立, 等待/可重试凭据 */
    ESP_PROV_JOINING = 2,     /**< 正在连接目标 WiFi */
    ESP_PROV_CONNECTED = 3,   /**< 目标 WiFi 已连接并取得 IP */
    ESP_PROV_FAILED = 4       /**< 最近一次连接失败, AP/Server 仍保留 */
} ESP_ProvState_t;

/**
 * @brief  获取最近一次 AT+CWJAP? 查询到的 SSID
 * @param  out      输出缓冲, 末尾自动补 '\0'
 * @param  out_len  缓冲容量 (建议 >= ESP_SSID_MAX_LEN + 1)
 * @retval SSID 字符数; 尚未获取时返回 0 且 out[0] == '\0'
 */
int ESP_GetSsid(char *out, size_t out_len);

/** @brief 获取缓存的信号强度 (dBm, 负值); 返回 ESP_RSSI_INVALID 表示无效 */
int ESP_GetRssi(void);

/** @brief 获取缓存的 AP 信道号 (1~14); 返回 ESP_CHANNEL_INVALID 表示无效 */
int ESP_GetChannel(void);

/** @brief 更新缓存的 SSID (shell 发起连接时可先写入目标 SSID) */
void ESP_SetSsid(const char *ssid);

/**
 * @brief  发送 AT+CWJAP? 并更新 SSID/信道/RSSI 缓存
 * @param  timeout_ms 等待 AT 响应的超时时间
 * @retval HAL_OK=模块返回 OK; 其他=通信失败/ERROR/超时 (已解析字段仍会更新)
 */
HAL_StatusTypeDef ESP_QueryLinkInfo(uint32_t timeout_ms);

/** @brief 立即查询 STA IP 与链路信息; 供 shell 切换 WiFi 后刷新 UI 缓存 */
int ESP_RefreshNetworkInfo(void);

/** @brief 当前外网连通性状态 (ESP_INET_*) */
uint8_t ESP_InternetState(void);

/** @brief 连续外网探测失败次数; 探测成功后清零 */
uint8_t ESP_InternetFailCount(void);

/**
 * @brief 立即执行一轮外网 TCP 探测并更新状态/失败计数
 * @retval 1=至少一个探测端点可连接; 0=未连接 WiFi 或全部端点失败
 */
uint8_t ESP_CheckInternet(void);

/* ---------------- 外网天气 (HTTP + 开放天气接口) ---------------- */

#define ESP_WX_TEMP_INVALID_X10   32767  /**< int16_t 无效温度标记 */
#define ESP_WX_WIND_INVALID_X10   65535U /**< uint16_t 无效风速标记 */
#define ESP_WX_HUMIDITY_INVALID   255U
#define ESP_WX_CODE_INVALID       255U

#define ESP_WX_STATE_NEVER        0U     /**< 尚未成功获取过天气 */
#define ESP_WX_STATE_OK           1U     /**< 最近一次查询成功 */
#define ESP_WX_STATE_FAILED       2U     /**< 最近一次查询失败 (可能仍保留旧数据) */
#define ESP_WX_STATE_BUSY         3U     /**< 正在进行 HTTP 事务 */

/**
 * @brief 紧凑天气缓存; 温度/风速均放大 10 倍, 风速单位 m/s
 * @note  code 采用 WMO Weather interpretation code; obs_time 为 "HH:MM"。
 */
typedef struct
{
    int16_t  temp_x10;
    uint16_t wind_x10;
    uint8_t  humidity;
    uint8_t  code;
    uint8_t  state;
    char     obs_time[6];
    uint32_t version;       /**< 每次成功解析后递增, UI 据此变化检测 */
} ESP_Weather_t;

/** @brief 复制当前天气缓存; 从未成功时返回 0, 但结构体仍会被填充为无效值 */
uint8_t ESP_GetWeather(ESP_Weather_t *out);

/** @brief 天气数据版本号, 成功更新后变化 */
uint32_t ESP_WeatherVersion(void);

/**
 * @brief  立即通过独立 CIPMUX link 请求一次天气 (阻塞数秒)
 * @note   不能在中断中调用; 会与 App TCP 连接共存, 但事务期间主循环会等待。
 */
HAL_StatusTypeDef ESP_WeatherUpdate(void);

/* 当前坐标来源; 手动设置后本次运行会关闭自动 IP 定位, 直到重新使能 auto */
#define ESP_WX_LOC_SRC_DEFAULT  0U  /**< 固件内置默认坐标 */
#define ESP_WX_LOC_SRC_IP       1U  /**< 最近一次 IP 定位成功 */
#define ESP_WX_LOC_SRC_MANUAL   2U  /**< shell/App 手动下发坐标 */

/** @brief 设置天气查询纬度/经度 (范围检查并规范化到 4 位小数); 同时关闭自动定位 */
HAL_StatusTypeDef ESP_WeatherSetLocation(const char *latitude,
                                         const char *longitude);

/** @brief 读取当前查询坐标 */
void ESP_WeatherGetLocation(char *latitude, size_t lat_len,
                            char *longitude, size_t lon_len);

/** @brief 当前坐标来源 (ESP_WX_LOC_SRC_*) */
uint8_t ESP_WeatherLocationSource(void);

/** @brief 自动 IP 定位是否处于使能状态 */
uint8_t ESP_WeatherAutoLocateEnabled(void);

/**
 * @brief 立即通过 IP 地理服务获取城市级经纬度 (阻塞数秒)
 * @note  无论自动定位是否被手动坐标关闭都可手动调用; 成功后坐标来源变为 IP。
 */
HAL_StatusTypeDef ESP_WeatherLocate(void);

/** @brief 使能/关闭后续天气更新前的自动 IP 定位; 重新使能时会刷新一次位置 */
void ESP_WeatherSetAutoLocate(uint8_t enable);

/** @brief 当前 TCP Server 监听端口 */
uint16_t ESP_GetTcpPort(void);

/**
 * @brief  发送 AT+CWSTATE? 主动查询并同步一次连接状态
 * @param  timeout_ms 等待 AT 响应的超时时间
 * @retval HAL_OK=已解析状态; 其他=模块无响应或响应格式不支持
 */
HAL_StatusTypeDef ESP_RefreshWifiState(uint32_t timeout_ms);

/**
 * @brief  非阻塞解析主循环空档期收到的异步 URC (如 WIFI GOT IP / WIFI DISCONNECT)
 * @note   只能在 AT 命令同步流程之外调用; 命令响应已由各等待函数消费.
 */
void ESP_PollEvents(void);

/* ---------------- 自动联网 + TCP Server / 数据发送 ---------------- */
/**
 * @brief  联网与 TCP Server 维护状态机, 在主循环中反复调用
 *
 * 流程: AT 探活/关回显 -> CWMODE=1(STA) -> CWJAP 连接热点(仅配置了 SSID 时)
 *       -> CIPMUX=1 + CIPSERVER=1,8080 -> 跟踪 App 接入/断开。
 *       WiFi 断开后自动按固定间隔重连并重建 Server。
 * @note   连接/建服 AT 事务会阻塞数秒; Server 运行后每隔 10s 用
 *         AT+CWJAP? 低速刷新一次 SSID/信道/RSSI, 该查询通常很快返回。
 */
void ESP_NetTask(void);

/* ---------------- 首次联网 SNTP 校时 ---------------- */

typedef struct
{
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;
} ESP_SntpTime_t;

/**
 * @brief SNTP 状态机：首次联网并建立 TCP Server 后尝试同步一次 UTC 时间
 * @note  由 ESP_NetTask 内部调度；成功或超过尝试次数后本运行周期不再查询。
 */
void ESP_TimeSyncTask(uint32_t now);

/** @brief 取走一次成功的 SNTP 时间（UTC asctime 字段）；未就绪返回 0 */
uint8_t ESP_TakeSntpTime(ESP_SntpTime_t *out);

/** @brief 本次上电是否已完成首次 SNTP 尝试（成功或放弃） */
uint8_t ESP_TimeSyncFinished(void);

/* ---------------- WiFi 配网 (App 0x21 帧 / SoftAP 回退) ---------------- */

/**
 * @brief 缓存 App 下发的 SSID/密码, 并请求状态机在下一轮执行 AT+CWJAP
 * @note  本函数只拷贝凭据和置标志, 不发送 AT, 可在协议解析回调中调用。
 * @retval ESP_PROV_CODE_OK=已接受; 其他=长度/字符非法
 */
uint8_t ESP_WifiProvisionRequest(const uint8_t *ssid, uint8_t ssid_len,
                                 const uint8_t *password, uint8_t password_len);

/** @brief 保存外部 (如 shell connect) 使用的凭据到 RAM 与 MCU Flash, 供重启自动回连 */
void ESP_SaveWifiCredential(const char *ssid, const char *password);

/** @brief 立即进入 SoftAP 配网会话 (实际 AT 配置由 ESP_NetTask 异步完成) */
void ESP_EnterProvisioning(void);

uint8_t  ESP_ProvisionActive(void);       /**< SoftAP 配网会话是否进行中 */
uint8_t  ESP_ProvisionIsApReady(void);    /**< CWMODE=3 + CWSAP 是否已配置 */
uint8_t  ESP_ProvisionGetState(void);     /**< ESP_ProvState_t */
uint8_t  ESP_ProvisionGetCode(void);      /**< 最近结果码 ESP_PROV_CODE_* */
uint32_t ESP_ProvisionGetEventId(void);   /**< 每次 JOINING/结果更新递增, 供上层去重 */
const char *ESP_ProvisionGetApSsid(void);
const char *ESP_ProvisionGetApPassword(void);

/** @brief 取已连接 STA 的 IPv4 四字节; 未连接或地址无效时返回 0 */
uint8_t ESP_ProvisionGetIpBytes(uint8_t ip[4]);

uint8_t ESP_TcpReady(void);       /**< 是否已有 App 客户端接入, 可调用 ESP_TcpSend */
uint8_t ESP_TcpServerUp(void);    /**< TCP Server 是否已创建并监听 */
int     ESP_TcpClientId(void);    /**< 当前数据链路 ID (0~4); 无客户端时为 -1 */

/**
 * @brief  向当前 App 客户端发送一帧数据 (自动完成 CIPSEND / '>' / payload / SEND OK)
 * @param  data       负载指针, 调用方需保证 payload 长度与 len 一致
 * @param  len        负载字节数 (JSON 建议以 '\n' 结尾供 App 按行拆包)
 * @param  timeout_ms 等待 '>' 提示符和 SEND OK 的总超时
 * @retval HAL_OK=发送成功; HAL_ERROR=链路错误/客户端已关闭; HAL_TIMEOUT=超时
 */
HAL_StatusTypeDef ESP_TcpSend(const char *data, uint16_t len, uint32_t timeout_ms);

/**
 * @brief  读取 TCP 客户端下发的应用数据 (模块 +IPD 负载, 非阻塞)
 * @param  out      输出缓冲, 末尾自动补 '\0'
 * @param  max_len  缓冲容量 (需计入结尾 '\0')
 * @retval 实际读出的字节数; 0 表示暂无下行数据
 * @note   数据按 TCP 字节流原样缓存, 可能包含半行或多行, 调用方按 '\n' 自行拆包。
 */
int ESP_TcpRead(char *out, size_t max_len);

/** @brief TCP 下行接收缓冲中当前可读字节数 */
int ESP_TcpRxAvailable(void);

/* ---------------- 初始化 / 中断回调 ---------------- */
void ESP_Init(void);             /**< 清零环形缓冲并开启 USART2 单字节接收中断 */
void ESP_RxCpltCallback(void);   /**< USART2 接收完成回调 (由 serial.c 的分发函数调用) */
void ESP_UartErrorCallback(void);/**< USART2 错误恢复回调 (由 serial.c 分发) */

/** @brief 环形缓冲满导致的丢弃字节数 / UART 硬件错误次数 */
uint32_t ESP_GetRxDropCount(void);
uint32_t ESP_GetUartErrorCount(void);

/* ---------------- AT 指令底层原语 ---------------- */
/**
 * @brief  发送 AT 指令并等待 OK/ERROR (不捕获响应内容)
 * @retval HAL_OK=收到 OK; HAL_ERROR=收到 ERROR; HAL_TIMEOUT=超时
 */
HAL_StatusTypeDef ESP_SendAT(const char *cmd, uint32_t timeout_ms);

/**
 * @brief  发送 AT 指令, 捕获完整响应到 resp_buf, 并等待 expect 子串出现
 * @param  cmd      指令内容 (不含 \r\n, 可为 NULL 表示只等响应不发指令)
 * @param  expect   要等待的子串 (如 "OK"), 为 NULL 则仅靠超时/ERROR 结束
 * @param  resp_buf 响应输出缓冲 (会被追加 '\0')
 * @param  resp_len resp_buf 容量
 * @retval HAL_OK=命中 expect; HAL_ERROR=命中 ERROR; HAL_TIMEOUT=超时
 */
HAL_StatusTypeDef ESP_SendAT_WaitResp(const char *cmd, const char *expect,
                                      char *resp_buf, size_t resp_len,
                                      uint32_t timeout_ms);

/* ---------------- 命令层常用: 发送并实时打印 ---------------- */
/**
 * @brief  发送一条 AT 指令, 把收到的响应逐段 printf 出来, 直到 OK/ERROR 或超时
 * @note   命中 OK/ERROR 后再排空 ~200ms 尾部即提前返回, 无需等满整个 timeout
 * @retval HAL_OK=OK; HAL_ERROR=ERROR; HAL_TIMEOUT=超时
 */
HAL_StatusTypeDef ESP_ExecAndPrint(const char *cmd, uint32_t timeout_ms);

/* ---------------- 发送 ---------------- */
/** @brief 格式化发送到 ESP8266 (自动追加, 不含 \r\n) */
int  ESP_Printf(const char *fmt, ...);

/* ---------------- 接收读取 ---------------- */
/** @brief 阻塞等待第一个数据包, 读到即返回 (不循环读满) */
int  ESP_GetResponse(char *out, size_t out_len, uint32_t timeout_ms);
/** @brief 环形缓冲中当前可读字节数 */
int  ESP_RX_Available(void);
/** @brief 从环形缓冲读取最多 max_len 字节到 out (非阻塞) */
int  ESP_RX_Read(char *out, size_t max_len);
/** @brief 清空环形缓冲 (头尾指针归零) */
void ESP_RX_Flush(void);
/** @brief 窥视当前缓冲内容 (静态缓冲, 非线程安全, 不推进读指针) */
const char* ESP_RX_Peek(void);

#endif /* __ESP8266_H */
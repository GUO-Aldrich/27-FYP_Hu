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
 *   缓冲满时新数据会覆盖未读数据 (无溢出保护), 调用方应及时消费缓冲.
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
#define ESP_JSON_PERIOD_MS   1000U   /**< 健康数据 JSON 推送周期 */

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
 * @note   仅在执行连接/建服 AT 事务时阻塞数秒, 稳定运行后常规调用不阻塞。
 */
void ESP_NetTask(void);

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
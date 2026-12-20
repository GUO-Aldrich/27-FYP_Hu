/**
 * @file    health_proto.h
 * @brief   App <-> STM32 健康数据二进制协议 (帧构造、CRC16、流式解帧)
 *
 * 帧格式 (多字节整数小端):
 *   AA 55 | VER | TYPE | SEQ | LEN_L LEN_H | PAYLOAD[LEN] | CRC_L CRC_H
 *
 * CRC16/MODBUS 校验范围: VER + TYPE + SEQ + LEN + PAYLOAD, 不含 AA 55。
 *
 * 解析器同时兼容旧版文本/JSON 行: 不是 AA 55 帧头的字节会进入文本行缓冲,
 * 遇到 CR/LF 后通过文本回调输出。
 */
#ifndef HEALTH_PROTO_H
#define HEALTH_PROTO_H

#include <stdint.h>

#define HP_SOF0              0xAAu
#define HP_SOF1              0x55u
#define HP_VERSION           0x01u

#define HP_TYPE_HELLO        0x01u
#define HP_TYPE_PING         0x02u
#define HP_TYPE_PONG         0x03u
#define HP_TYPE_ENV_DATA     0x10u
#define HP_TYPE_VITALS_DATA  0x11u
#define HP_TYPE_WAVE_DATA    0x12u
#define HP_TYPE_PARAMS       0x13u
#define HP_TYPE_COMMAND      0x20u
#define HP_TYPE_WIFI_PROV    0x21u
#define HP_TYPE_WIFI_STATUS  0x22u
#define HP_TYPE_ACK          0x7Fu

/* TYPE_COMMAND(0x20) 子命令 */
#define HP_CMD_SET_TIME      0x01u
#define HP_SET_TIME_LEN      7u  /* cmd + int16 时区分钟 + uint32 UTC 秒 */

/* COMMAND ACK 结果码（payload 第 2 字节） */
#define HP_ACK_OK            0u
#define HP_ACK_BAD_FORMAT    1u
#define HP_ACK_OUT_OF_RANGE  2u
#define HP_ACK_UNSUPPORTED   3u

#define HP_HEADER_LEN        7u   /* AA 55 + VER/TYPE/SEQ/LEN_L/LEN_H */
#define HP_CRC_LEN           2u
#define HP_FRAME_OVERHEAD    (HP_HEADER_LEN + HP_CRC_LEN)
/* WiFi 配网负载最大为 2 + 32(SSID) + 63(密码) = 97 字节, 预留少量余量。 */
#define HP_MAX_PAYLOAD_LEN   110u
#define HP_MAX_FRAME_LEN     (HP_FRAME_OVERHEAD + HP_MAX_PAYLOAD_LEN)
#define HP_TEXT_BUF_SIZE     160u

typedef struct {
    uint8_t        version;
    uint8_t        type;
    uint8_t        seq;
    uint16_t       len;
    const uint8_t *payload;
} hp_frame_t;

typedef void (*hp_frame_cb_t)(const hp_frame_t *frame, void *user);

/** text 不保证以 '\0' 结尾? 本实现保证回调前已写结束符, len 不含结束符。 */
typedef void (*hp_text_cb_t)(const char *text, uint16_t len, void *user);

typedef struct {
    uint8_t  state;             /* 0=等AA, 1=等55, 2=收帧体, 3=丢弃超长帧 */
    uint16_t idx;
    uint16_t payload_len;
    uint16_t total_len;
    uint16_t discard_remaining;
    uint16_t text_len;
    uint8_t  text_overflow;
    char     text_buf[HP_TEXT_BUF_SIZE];
    uint8_t  body[5u + HP_MAX_PAYLOAD_LEN + HP_CRC_LEN];
} hp_parser_t;

uint16_t HP_Crc16(const uint8_t *data, uint16_t len);

/**
 * @brief 构造一帧
 * @return 完整帧长度; 参数错误或输出缓冲不足时返回 0
 */
uint16_t HP_BuildFrame(uint8_t *out,
                       uint16_t out_size,
                       uint8_t type,
                       uint8_t seq,
                       const uint8_t *payload,
                       uint16_t payload_len);

void HP_ParserInit(hp_parser_t *parser);

/** 仅回调合法二进制帧, 文本字节会被忽略 (保留给纯二进制链路)。 */
void HP_ParserFeed(hp_parser_t *parser,
                   const uint8_t *data,
                   uint16_t len,
                   hp_frame_cb_t frame_cb,
                   void *user);

/** 同时处理二进制帧和 CR/LF 分隔的旧版文本/JSON 行。 */
void HP_ParserFeedEx(hp_parser_t *parser,
                     const uint8_t *data,
                     uint16_t len,
                     hp_frame_cb_t frame_cb,
                     hp_text_cb_t text_cb,
                     void *user);

#endif /* HEALTH_PROTO_H */

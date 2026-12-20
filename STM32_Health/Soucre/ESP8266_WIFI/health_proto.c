#include "health_proto.h"
#include <string.h>

uint16_t HP_Crc16(const uint8_t *data, uint16_t len)
{
    uint16_t crc = 0xFFFFu;
    uint16_t i;
    uint8_t bit;

    if (data == 0) {
        return 0u;
    }

    for (i = 0u; i < len; i++) {
        crc ^= (uint16_t)data[i];

        for (bit = 0u; bit < 8u; bit++) {
            if ((crc & 0x0001u) != 0u) {
                crc = (uint16_t)((crc >> 1) ^ 0xA001u);
            } else {
                crc = (uint16_t)(crc >> 1);
            }
        }
    }

    return crc;
}

uint16_t HP_BuildFrame(uint8_t *out,
                       uint16_t out_size,
                       uint8_t type,
                       uint8_t seq,
                       const uint8_t *payload,
                       uint16_t payload_len)
{
    uint16_t crc;
    uint16_t crc_pos;

    if ((out == 0) || (payload_len > HP_MAX_PAYLOAD_LEN)) {
        return 0u;
    }

    if ((payload_len > 0u) && (payload == 0)) {
        return 0u;
    }

    if (out_size < (uint16_t)(HP_FRAME_OVERHEAD + payload_len)) {
        return 0u;
    }

    out[0] = HP_SOF0;
    out[1] = HP_SOF1;
    out[2] = HP_VERSION;
    out[3] = type;
    out[4] = seq;
    out[5] = (uint8_t)(payload_len & 0xFFu);
    out[6] = (uint8_t)((payload_len >> 8) & 0xFFu);

    if (payload_len > 0u) {
        (void)memcpy(&out[HP_HEADER_LEN], payload, payload_len);
    }

    /* CRC 不包含帧头 AA 55, 从 VER 开始计算 5 + LEN 字节。 */
    crc = HP_Crc16(&out[2], (uint16_t)(5u + payload_len));
    crc_pos = (uint16_t)(HP_HEADER_LEN + payload_len);

    out[crc_pos] = (uint8_t)(crc & 0xFFu);
    out[crc_pos + 1u] = (uint8_t)((crc >> 8) & 0xFFu);

    return (uint16_t)(crc_pos + HP_CRC_LEN);
}

void HP_ParserInit(hp_parser_t *parser)
{
    if (parser == 0) {
        return;
    }

    (void)memset(parser, 0, sizeof(*parser));
}

static void hp_reset(hp_parser_t *parser)
{
    parser->state = 0u;
    parser->idx = 0u;
    parser->payload_len = 0u;
    parser->total_len = 0u;
    parser->discard_remaining = 0u;
}

static void hp_text_append(hp_parser_t *parser,
                           uint8_t byte,
                           hp_text_cb_t text_cb,
                           void *user)
{
    if ((byte == (uint8_t)'\n') || (byte == (uint8_t)'\r')) {
        if ((parser->text_len > 0u || parser->text_overflow) &&
            (text_cb != 0)) {
            if (parser->text_overflow &&
                parser->text_len < (uint16_t)(HP_TEXT_BUF_SIZE - 1u)) {
                parser->text_buf[parser->text_len++] = '~';
            }
            parser->text_buf[parser->text_len] = '\0';
            text_cb(parser->text_buf, parser->text_len, user);
        }

        parser->text_len = 0u;
        parser->text_overflow = 0u;
        return;
    }

    if (parser->text_overflow) {
        return;
    }

    if (parser->text_len < (uint16_t)(HP_TEXT_BUF_SIZE - 1u)) {
        parser->text_buf[parser->text_len++] = (char)byte;
    } else {
        parser->text_overflow = 1u;
    }
}

void HP_ParserFeedEx(hp_parser_t *parser,
                     const uint8_t *data,
                     uint16_t len,
                     hp_frame_cb_t frame_cb,
                     hp_text_cb_t text_cb,
                     void *user)
{
    uint16_t i;

    if ((parser == 0) || (data == 0)) {
        return;
    }

    for (i = 0u; i < len; i++) {
        uint8_t byte = data[i];

        /* 状态 0: 等待帧头第一个 0xAA；其他字节按文本/JSON 行处理。 */
        if (parser->state == 0u) {
            if (byte == HP_SOF0) {
                parser->state = 1u;
            } else {
                hp_text_append(parser, byte, text_cb, user);
            }
            continue;
        }

        /* 状态 1: 等待帧头第二个 0x55。 */
        if (parser->state == 1u) {
            if (byte == HP_SOF1) {
                parser->state = 2u;
                parser->idx = 0u;
                parser->payload_len = 0u;
                parser->total_len = 0u;

                /* 已确认进入二进制帧，丢弃尚未遇到换行的半截文本。 */
                parser->text_len = 0u;
                parser->text_overflow = 0u;
            } else if (byte == HP_SOF0) {
                /* 当前 0xAA 可能是新帧头第一个字节，保持状态 1。 */
            } else {
                parser->state = 0u;
                hp_text_append(parser, HP_SOF0, text_cb, user);
                hp_text_append(parser, byte, text_cb, user);
            }
            continue;
        }

        /* 超长负载: 按长度跳过本帧剩余字节，避免把负载误当成文本。 */
        if (parser->state == 3u) {
            if (parser->discard_remaining > 0u) {
                parser->discard_remaining--;
            }
            if (parser->discard_remaining == 0u) {
                hp_reset(parser);
            }
            continue;
        }

        /* 状态 2: VER/TYPE/SEQ/LEN + PAYLOAD + CRC。 */
        if (parser->idx >= (uint16_t)sizeof(parser->body)) {
            hp_reset(parser);
            continue;
        }

        parser->body[parser->idx] = byte;
        parser->idx++;

        /* 前 5 个字节是 VER/TYPE/SEQ/LEN_L/LEN_H。 */
        if (parser->idx == 5u) {
            parser->payload_len =
                (uint16_t)parser->body[3] |
                ((uint16_t)parser->body[4] << 8);

            if (parser->payload_len > HP_MAX_PAYLOAD_LEN) {
                parser->total_len =
                    (uint16_t)(5u + parser->payload_len + HP_CRC_LEN);
                parser->discard_remaining =
                    (uint16_t)(parser->total_len - parser->idx);
                parser->state = 3u;
                continue;
            }

            parser->total_len =
                (uint16_t)(5u + parser->payload_len + HP_CRC_LEN);
        }

        if ((parser->total_len != 0u) &&
            (parser->idx >= parser->total_len)) {
            uint16_t data_len = (uint16_t)(5u + parser->payload_len);
            uint16_t crc_pos = (uint16_t)(5u + parser->payload_len);

            uint16_t recv_crc =
                (uint16_t)parser->body[crc_pos] |
                ((uint16_t)parser->body[crc_pos + 1u] << 8);

            uint16_t calc_crc = HP_Crc16(parser->body, data_len);

            if ((recv_crc == calc_crc) &&
                (parser->body[0] == HP_VERSION) &&
                (frame_cb != 0)) {
                hp_frame_t frame;

                frame.version = parser->body[0];
                frame.type = parser->body[1];
                frame.seq = parser->body[2];
                frame.len = parser->payload_len;
                frame.payload = &parser->body[5];

                frame_cb(&frame, user);
            }

            hp_reset(parser);
        }
    }
}

void HP_ParserFeed(hp_parser_t *parser,
                   const uint8_t *data,
                   uint16_t len,
                   hp_frame_cb_t frame_cb,
                   void *user)
{
    HP_ParserFeedEx(parser, data, len, frame_cb, 0, user);
}

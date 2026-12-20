package com.stm32.health

import org.json.JSONObject
import java.io.ByteArrayOutputStream

data class HealthData(
    val heartRate: Double?,
    val oxygen: Double?,
    val environmentTemperature: Double?,
    val humidity: Double?,
    val measurementValid: Boolean,
    val bodyTemperature: Double? = null,
    val bodyValid: Boolean = false,
    val fingerContact: Boolean = false,
    val environmentValid: Boolean = true,
    val containsVitals: Boolean = false,
    val containsEnvironment: Boolean = false,
    val containsBody: Boolean = false,
    val sequence: Int? = null,
    val source: String = "JSON"
)

data class WaveformData(
    val channel: Int,
    val format: Int,
    val sampleRateHz: Int,
    val samples: DoubleArray,
    val sequence: Int? = null
)

object HealthDataParser {
    fun parse(line: String): HealthData {
        val json = JSONObject(line)
        val valid = json.optInt("valid", 1) == 1
        val hasEnvironment = json.has("env_temp") || json.has("humidity")
        val hasBody = json.has("body_temp") || json.has("body_temperature")
        val environmentValid = json.optInt(
            "env_valid",
            if (hasEnvironment) 1 else 0
        ) == 1
        val bodyValid = json.optInt(
            "body_valid",
            if (hasBody) 1 else 0
        ) == 1
        val contact = json.optInt("contact", if (bodyValid) 1 else 0) == 1

        return HealthData(
            heartRate = if (valid) json.finiteDouble("hr") else null,
            oxygen = if (valid) json.finiteDouble("spo2") else null,
            environmentTemperature = json.finiteDouble("env_temp"),
            humidity = json.finiteDouble("humidity"),
            measurementValid = valid,
            bodyTemperature = json.finiteDouble("body_temp")
                ?: json.finiteDouble("body_temperature"),
            bodyValid = bodyValid,
            fingerContact = contact,
            environmentValid = environmentValid,
            containsVitals = json.has("hr") || json.has("spo2") || json.has("valid"),
            containsEnvironment = hasEnvironment,
            containsBody = hasBody,
            source = "JSON"
        )
    }

    fun parseWaveformJson(line: String): WaveformData? {
        return try {
            val json = JSONObject(line)
            val array = when {
                json.has("wave") -> json.optJSONArray("wave")
                json.has("ppg") -> json.optJSONArray("ppg")
                json.has("ir") -> json.optJSONArray("ir")
                else -> null
            } ?: return null

            val samples = DoubleArray(array.length()) { index ->
                array.optDouble(index, Double.NaN)
            }.filter { it.isFinite() }.toDoubleArray()

            if (samples.isEmpty()) return null

            WaveformData(
                channel = json.optInt("wave_ch", 0),
                format = if (json.optInt("wave_fmt", 0) == 1) 1 else 0,
                sampleRateHz = json.optInt("wave_fs", 50),
                samples = samples,
                sequence = null
            )
        } catch (_: Exception) {
            null
        }
    }

    private fun JSONObject.finiteDouble(name: String): Double? {
        if (!has(name) || isNull(name)) return null
        val value = optDouble(name, Double.NaN)
        return value.takeIf { it.isFinite() }
    }
}

/**
 * App 与 STM32/ESP8266 约定的二进制通信协议。
 *
 * 帧格式（多字节整数均为小端）：
 *   AA 55 | VER | TYPE | SEQ | LEN_L LEN_H | PAYLOAD[LEN] | CRC_L CRC_H
 *
 * CRC16/MODBUS：多项式 0xA001（反射），初值 0xFFFF；
 * 校验范围为 VER、TYPE、SEQ、LEN 和 PAYLOAD，不包含帧头 AA 55。
 */
object HealthProtocol {
    const val SOF0: Int = 0xAA
    const val SOF1: Int = 0x55
    const val VERSION: Int = 0x01

    const val TYPE_HELLO: Int = 0x01
    const val TYPE_PING: Int = 0x02
    const val TYPE_PONG: Int = 0x03
    const val TYPE_ENV_DATA: Int = 0x10
    const val TYPE_VITALS_DATA: Int = 0x11
    const val TYPE_WAVEFORM_DATA: Int = 0x12
    const val TYPE_DEVICE_PARAMS: Int = 0x13
    const val TYPE_COMMAND: Int = 0x20
    const val TYPE_WIFI_PROVISION: Int = 0x21
    const val TYPE_WIFI_STATUS: Int = 0x22
    const val TYPE_ACK: Int = 0x7F

    const val WIFI_SSID_MAX_BYTES: Int = 32
    const val WIFI_PASSWORD_MAX_BYTES: Int = 63

    // WIFI_STATUS 负载：state, code[, IPv4 4 bytes]
    const val WIFI_STATE_CONNECTING: Int = 1
    const val WIFI_STATE_CONNECTED: Int = 2
    const val WIFI_STATE_FAILED: Int = 3

    // 与设备端约定的结果码；0 表示已接收/成功，非 0 为失败原因。
    const val WIFI_CODE_OK: Int = 0
    const val WIFI_CODE_BAD_FORMAT: Int = 1
    const val WIFI_CODE_SSID_INVALID: Int = 2
    const val WIFI_CODE_PASSWORD_INVALID: Int = 3
    const val WIFI_CODE_NOT_READY: Int = 4
    const val WIFI_CODE_CONNECT_TIMEOUT: Int = 5
    const val WIFI_CODE_AUTH_FAILED: Int = 6
    const val WIFI_CODE_AP_NOT_FOUND: Int = 7
    const val WIFI_CODE_AT_ERROR: Int = 8
    const val WIFI_CODE_SAVE_FAILED: Int = 9
    const val WIFI_CODE_UNKNOWN: Int = 127

    // COMMAND(0x20) 子命令与 ACK 结果码，和 STM32 health_proto.h 对齐。
    const val CMD_SET_TIME: Int = 0x01
    const val ACK_CODE_OK: Int = 0
    const val ACK_CODE_BAD_FORMAT: Int = 1
    const val ACK_CODE_OUT_OF_RANGE: Int = 2
    const val ACK_CODE_UNSUPPORTED: Int = 3

    const val ENV_PAYLOAD_LEN: Int = 5
    const val VITALS_PAYLOAD_LEN: Int = 7
    const val WAVE_HEADER_LEN: Int = 4
    const val MAX_PAYLOAD_LEN: Int = 256

    const val VITALS_FLAG_VALID: Int = 0x01
    const val VITALS_FLAG_BODY_VALID: Int = 0x02
    const val VITALS_FLAG_CONTACT: Int = 0x04

    const val WAVE_FORMAT_INT16_LE: Int = 0
    const val WAVE_FORMAT_INT32_LE: Int = 1
    const val HEADER_LEN: Int = 7
    const val CRC_LEN: Int = 2

    fun encode(type: Int, seq: Int, payload: ByteArray = ByteArray(0)): ByteArray {
        require(payload.size <= MAX_PAYLOAD_LEN) { "payload too long" }

        val frame = ByteArray(HEADER_LEN + payload.size + CRC_LEN)
        frame[0] = SOF0.toByte()
        frame[1] = SOF1.toByte()
        frame[2] = VERSION.toByte()
        frame[3] = (type and 0xFF).toByte()
        frame[4] = (seq and 0xFF).toByte()
        frame[5] = (payload.size and 0xFF).toByte()
        frame[6] = ((payload.size ushr 8) and 0xFF).toByte()
        payload.copyInto(frame, destinationOffset = HEADER_LEN)

        val crcOffset = HEADER_LEN + payload.size
        val crc = crc16(frame, dataOffset = 2, length = HEADER_LEN - 2 + payload.size)
        frame[crcOffset] = (crc and 0xFF).toByte()
        frame[crcOffset + 1] = ((crc ushr 8) and 0xFF).toByte()
        return frame
    }

    fun validateWifiCredentials(ssid: String, password: String): String? {
        val ssidBytes = ssid.trim().toByteArray(Charsets.UTF_8)
        val passwordBytes = password.toByteArray(Charsets.UTF_8)

        if (ssid.isBlank()) {
            return "请输入要连接的 WiFi 名称"
        }
        if (ssidBytes.size > WIFI_SSID_MAX_BYTES) {
            return "WiFi 名称按 UTF-8 编码后不能超过 $WIFI_SSID_MAX_BYTES 字节（当前 ${ssidBytes.size}）"
        }
        if (passwordBytes.size > WIFI_PASSWORD_MAX_BYTES) {
            return "WiFi 密码不能超过 $WIFI_PASSWORD_MAX_BYTES 字节"
        }
        if (passwordBytes.size in 1..7) {
            return "WPA/WPA2 密码至少 8 位；如果是开放网络请将密码留空"
        }
        return null
    }

    /**
     * 配网负载：[SSID_LEN][SSID UTF-8][PWD_LEN][PWD UTF-8]。
     * 总长度最多 2 + 32 + 63 = 97 字节；调用前应先通过 [validateWifiCredentials]。
     */
    fun encodeWifiProvisionPayload(ssid: String, password: String): ByteArray {
        val ssidBytes = ssid.trim().toByteArray(Charsets.UTF_8)
        val passwordBytes = password.toByteArray(Charsets.UTF_8)

        require(ssidBytes.size in 1..WIFI_SSID_MAX_BYTES) { "invalid SSID length" }
        require(passwordBytes.size <= WIFI_PASSWORD_MAX_BYTES) { "password too long" }

        val payload = ByteArray(2 + ssidBytes.size + passwordBytes.size)
        payload[0] = ssidBytes.size.toByte()
        ssidBytes.copyInto(payload, destinationOffset = 1)

        val passwordLengthOffset = 1 + ssidBytes.size
        payload[passwordLengthOffset] = passwordBytes.size.toByte()
        passwordBytes.copyInto(payload, destinationOffset = passwordLengthOffset + 1)
        return payload
    }

    /**
     * 校时命令负载：
     * [0x01][UTC 偏移分钟 int16 LE][Unix UTC 秒 uint32 LE]，共 7 字节。
     */
    fun encodeSetTimePayload(offsetMinutes: Int, epochSeconds: Long): ByteArray {
        val payload = ByteArray(7)
        payload[0] = CMD_SET_TIME.toByte()

        val offset = offsetMinutes.coerceIn(-900, 900)
        payload[1] = (offset and 0xFF).toByte()
        payload[2] = ((offset shr 8) and 0xFF).toByte()

        val epoch = epochSeconds.coerceIn(0L, 0xFFFFFFFFL)
        val epochInt = epoch and 0xFFFFFFFFL
        payload[3] = (epochInt and 0xFF).toByte()
        payload[4] = ((epochInt shr 8) and 0xFF).toByte()
        payload[5] = ((epochInt shr 16) and 0xFF).toByte()
        payload[6] = ((epochInt shr 24) and 0xFF).toByte()
        return payload
    }

    fun commandAckText(code: Int): String = when (code) {
        ACK_CODE_OK -> "设置成功"
        ACK_CODE_BAD_FORMAT -> "时间帧格式或时区参数错误"
        ACK_CODE_OUT_OF_RANGE -> "时间超出设备 RTC 支持范围"
        ACK_CODE_UNSUPPORTED -> "设备不支持该校时子命令"
        else -> "设备返回未知结果码 $code"
    }

    /** 解析 TYPE_WIFI_STATUS 的 [state, code, optional IPv4] 负载。 */
    fun parseWifiStatus(frame: ProtocolFrame): WifiStatus? {
        if (frame.type != TYPE_WIFI_STATUS || frame.payload.size < 2) return null

        val state = frame.payload[0].toInt() and 0xFF
        val code = frame.payload[1].toInt() and 0xFF
        val ipv4 = if (frame.payload.size >= 6) {
            "${frame.payload[2].toInt() and 0xFF}." +
                "${frame.payload[3].toInt() and 0xFF}." +
                "${frame.payload[4].toInt() and 0xFF}." +
                (frame.payload[5].toInt() and 0xFF)
        } else {
            null
        }

        return WifiStatus(state, code, ipv4)
    }

    fun wifiStateName(state: Int): String = when (state) {
        WIFI_STATE_CONNECTING -> "连接中"
        WIFI_STATE_CONNECTED -> "已连接"
        WIFI_STATE_FAILED -> "连接失败"
        else -> "状态 $state"
    }

    fun wifiCodeText(code: Int): String = when (code) {
        WIFI_CODE_OK -> "成功 / 已接收"
        WIFI_CODE_BAD_FORMAT -> "配网帧格式错误"
        WIFI_CODE_SSID_INVALID -> "SSID 长度或编码不合法"
        WIFI_CODE_PASSWORD_INVALID -> "密码长度或格式不合法"
        WIFI_CODE_NOT_READY -> "设备配网状态机未就绪"
        WIFI_CODE_CONNECT_TIMEOUT -> "连接 WiFi 超时"
        WIFI_CODE_AUTH_FAILED -> "WiFi 认证失败，请检查密码"
        WIFI_CODE_AP_NOT_FOUND -> "未找到目标 WiFi，请检查名称和 2.4GHz 频段"
        WIFI_CODE_AT_ERROR -> "ESP-AT 指令执行失败"
        WIFI_CODE_SAVE_FAILED -> "凭据保存失败"
        else -> "未知错误码 $code"
    }

    fun crc16(data: ByteArray, dataOffset: Int = 0, length: Int = data.size): Int {
        var crc = 0xFFFF
        for (i in dataOffset until dataOffset + length) {
            crc = crc xor (data[i].toInt() and 0xFF)
            repeat(8) {
                crc = if ((crc and 0x0001) != 0) {
                    (crc ushr 1) xor 0xA001
                } else {
                    crc ushr 1
                }
            }
        }
        return crc and 0xFFFF
    }

    fun parseEnvironment(frame: ProtocolFrame): HealthData? {
        if (frame.type != TYPE_ENV_DATA || frame.payload.size != ENV_PAYLOAD_LEN) {
            return null
        }

        val status = frame.payload[0].toInt() and 0xFF
        val tempRaw = u16(frame.payload, 1)
        val humidityRaw = u16(frame.payload, 3)

        val temperatureCenti = if (tempRaw >= 0x8000) {
            tempRaw - 0x10000
        } else {
            tempRaw
        }
        val humidityCenti = humidityRaw
        val valid = (status and 0x01) != 0

        return HealthData(
            heartRate = null,
            oxygen = null,
            environmentTemperature = temperatureCenti / 100.0,
            humidity = humidityCenti / 100.0,
            measurementValid = false,
            environmentValid = valid,
            containsEnvironment = true,
            sequence = frame.seq,
            source = "BIN"
        )
    }

    fun parseVitals(frame: ProtocolFrame): HealthData? {
        if (frame.type != TYPE_VITALS_DATA ||
            frame.payload.size != VITALS_PAYLOAD_LEN
        ) {
            return null
        }

        val status = frame.payload[0].toInt() and 0xFF
        val hrRaw = u16(frame.payload, 1)
        val oxygenRaw = u16(frame.payload, 3)
        val bodyRaw = u16(frame.payload, 5)
        val bodyCenti = if (bodyRaw >= 0x8000) bodyRaw - 0x10000 else bodyRaw

        val vitalsValid = (status and VITALS_FLAG_VALID) != 0
        val bodyValid = (status and VITALS_FLAG_BODY_VALID) != 0
        val contact = (status and VITALS_FLAG_CONTACT) != 0

        return HealthData(
            heartRate = if (vitalsValid) hrRaw / 100.0 else null,
            oxygen = if (vitalsValid) oxygenRaw / 100.0 else null,
            environmentTemperature = null,
            humidity = null,
            measurementValid = vitalsValid,
            bodyTemperature = if (bodyValid) bodyCenti / 100.0 else null,
            bodyValid = bodyValid,
            fingerContact = contact,
            containsVitals = true,
            containsBody = true,
            sequence = frame.seq,
            source = "BIN"
        )
    }

    fun parseWaveform(frame: ProtocolFrame): WaveformData? {
        if (frame.type != TYPE_WAVEFORM_DATA ||
            frame.payload.size < WAVE_HEADER_LEN
        ) {
            return null
        }

        val channel = frame.payload[0].toInt() and 0xFF
        val format = frame.payload[1].toInt() and 0xFF
        val rate = u16(frame.payload, 2)
        val bodyLen = frame.payload.size - WAVE_HEADER_LEN

        return when (format) {
            WAVE_FORMAT_INT16_LE -> {
                if (bodyLen % 2 != 0) return null
                val count = bodyLen / 2
                val samples = DoubleArray(count)
                var offset = WAVE_HEADER_LEN

                for (i in 0 until count) {
                    val raw = u16(frame.payload, offset)
                    val signed = if (raw >= 0x8000) raw - 0x10000 else raw
                    samples[i] = signed.toDouble()
                    offset += 2
                }

                WaveformData(channel, format, rate, samples, frame.seq)
            }

            WAVE_FORMAT_INT32_LE -> {
                if (bodyLen % 4 != 0) return null
                val count = bodyLen / 4
                val samples = DoubleArray(count)
                var offset = WAVE_HEADER_LEN

                for (i in 0 until count) {
                    val raw = (frame.payload[offset].toInt() and 0xFF) or
                        ((frame.payload[offset + 1].toInt() and 0xFF) shl 8) or
                        ((frame.payload[offset + 2].toInt() and 0xFF) shl 16) or
                        ((frame.payload[offset + 3].toInt() and 0xFF) shl 24)
                    samples[i] = raw.toDouble()
                    offset += 4
                }

                WaveformData(channel, format, rate, samples, frame.seq)
            }

            else -> null
        }
    }

    fun summarize(frame: ProtocolFrame): String {
        return when (frame.type) {
            TYPE_HELLO -> {
                val name = String(frame.payload, Charsets.UTF_8)
                "HELLO" + if (name.isBlank()) "" else " \"$name\""
            }

            TYPE_PING -> "PING"
            TYPE_PONG -> "PONG"

            TYPE_ENV_DATA -> {
                val data = parseEnvironment(frame)
                if (data == null) {
                    "ENV 长度错误 len=${frame.payload.size}"
                } else {
                    val temp = data.environmentTemperature
                    val hum = data.humidity
                    "ENV valid=${if (data.environmentValid) 1 else 0} " +
                        "T=${format1(temp)}C H=${format1(hum)}%"
                }
            }

            TYPE_VITALS_DATA -> {
                val data = parseVitals(frame)
                if (data == null) {
                    "VITALS 长度错误 len=${frame.payload.size}"
                } else {
                    "VITALS valid=${if (data.measurementValid) 1 else 0} " +
                        "HR=${format1(data.heartRate, 0)} " +
                        "SpO2=${format1(data.oxygen, 0)} " +
                        "BodyT=${format1(data.bodyTemperature)}"
                }
            }

            TYPE_WAVEFORM_DATA -> {
                val wave = parseWaveform(frame)
                if (wave == null) {
                    "WAVE 格式/长度错误 len=${frame.payload.size}"
                } else {
                    "WAVE ch=${wave.channel} fs=${wave.sampleRateHz}Hz " +
                        "n=${wave.samples.size} fmt=${wave.format}"
                }
            }

            TYPE_DEVICE_PARAMS -> "PARAMS len=${frame.payload.size}"
            TYPE_COMMAND -> {
                if (frame.payload.size == 7 &&
                    (frame.payload[0].toInt() and 0xFF) == CMD_SET_TIME
                ) {
                    val offset = (frame.payload[1].toInt() and 0xFF) or
                        ((frame.payload[2].toInt() and 0xFF) shl 8)
                    val signedOffset = if (offset >= 0x8000) offset - 0x10000 else offset
                    "COMMAND SET_TIME tz=${signedOffset}min"
                } else {
                    "COMMAND len=${frame.payload.size}"
                }
            }

            TYPE_WIFI_PROVISION -> {
                val ssidLength = frame.payload.firstOrNull()?.toInt()?.and(0xFF)
                "WIFI_PROV ssidLen=${ssidLength ?: "?"} " +
                    "payload=${frame.payload.size}B（密码不显示）"
            }

            TYPE_WIFI_STATUS -> {
                val status = parseWifiStatus(frame)
                if (status == null) {
                    "WIFI_STATUS 长度错误 len=${frame.payload.size}"
                } else {
                    val ip = status.ipv4?.let { " ip=$it" }.orEmpty()
                    "WIFI_STATUS ${wifiStateName(status.state)} " +
                        "code=${status.code}${if (status.code != 0) " ${wifiCodeText(status.code)}" else ""}$ip"
                }
            }

            TYPE_ACK -> {
                if (frame.payload.size >= 2) {
                    val requestType = frame.payload[0].toInt() and 0xFF
                    val code = frame.payload[1].toInt() and 0xFF
                    "ACK for=0x${"%02X".format(requestType)} code=$code"
                } else {
                    "ACK len=${frame.payload.size}"
                }
            }

            else -> "TYPE=0x${"%02X".format(frame.type)} len=${frame.payload.size}"
        }
    }

    fun toHex(data: ByteArray, maxBytes: Int = 48): String {
        val count = minOf(data.size, maxBytes)
        val builder = StringBuilder(count * 3 + if (data.size > count) 4 else 0)
        for (i in 0 until count) {
            if (i > 0) builder.append(' ')
            builder.append("%02X".format(data[i].toInt() and 0xFF))
        }
        if (data.size > count) builder.append(" ...")
        return builder.toString()
    }

    private fun u16(data: ByteArray, offset: Int): Int {
        return (data[offset].toInt() and 0xFF) or
            ((data[offset + 1].toInt() and 0xFF) shl 8)
    }

    private fun format1(value: Double?, digits: Int = 1): String {
        if (value == null || !value.isFinite()) return "--"
        return String.format(java.util.Locale.US, "%.${digits}f", value)
    }
}

data class ProtocolFrame(
    val version: Int,
    val type: Int,
    val seq: Int,
    val payload: ByteArray
)

data class WifiStatus(
    val state: Int,
    val code: Int,
    val ipv4: String?
)

sealed class DecoderEvent {
    data class FrameReceived(val frame: ProtocolFrame, val raw: ByteArray) : DecoderEvent()
    data class TextLineReceived(val text: String) : DecoderEvent()
    data class DecodeError(val message: String) : DecoderEvent()
}

/**
 * TCP 字节流解码器：同一连接上优先识别二进制帧；不是帧头的数据按兼容 JSON 文本行处理。
 * 必须持续喂入字节，内部负责处理粘包、半包和跨 TCP 分段的完整帧。
 */
class StreamFrameDecoder {

    private val pending = ByteArrayOutputStream()

    fun feed(data: ByteArray, length: Int = data.size): List<DecoderEvent> {
        pending.write(data, 0, length)
        val bytes = pending.toByteArray()
        val events = ArrayList<DecoderEvent>()
        var pos = 0

        while (pos < bytes.size) {
            val first = bytes[pos].toInt() and 0xFF

            if (first != HealthProtocol.SOF0) {
                val newline = indexOfByte(bytes, '\n'.code.toByte(), pos)
                if (newline < 0) {
                    if (bytes.size - pos > MAX_TEXT_BUFFER) {
                        events += DecoderEvent.DecodeError("文本数据超过 $MAX_TEXT_BUFFER 字节且没有换行")
                        pos = bytes.size
                    }
                    break
                }

                var end = newline
                if (end > pos && bytes[end - 1].toInt() == '\r'.code) {
                    end--
                }
                val text = String(bytes, pos, end - pos, Charsets.UTF_8).trim()
                if (text.isNotEmpty()) {
                    events += DecoderEvent.TextLineReceived(text)
                }
                pos = newline + 1
                continue
            }

            if (bytes.size - pos < 2) {
                break
            }

            val second = bytes[pos + 1].toInt() and 0xFF
            if (second != HealthProtocol.SOF1) {
                events += DecoderEvent.DecodeError("检测到 0xAA 但第二字节不是 0x55，已跳过重新同步")
                pos++
                continue
            }

            if (bytes.size - pos < HealthProtocol.HEADER_LEN) {
                break
            }

            val version = bytes[pos + 2].toInt() and 0xFF
            val type = bytes[pos + 3].toInt() and 0xFF
            val seq = bytes[pos + 4].toInt() and 0xFF
            val payloadLen = (bytes[pos + 5].toInt() and 0xFF) or
                ((bytes[pos + 6].toInt() and 0xFF) shl 8)

            if (payloadLen > HealthProtocol.MAX_PAYLOAD_LEN) {
                events += DecoderEvent.DecodeError("帧长度字段非法：$payloadLen")
                pos++
                continue
            }

            val frameLen = HealthProtocol.HEADER_LEN +
                payloadLen + HealthProtocol.CRC_LEN

            if (bytes.size - pos < frameLen) {
                break
            }

            val crcPosition = pos + HealthProtocol.HEADER_LEN + payloadLen
            val receivedCrc = (bytes[crcPosition].toInt() and 0xFF) or
                ((bytes[crcPosition + 1].toInt() and 0xFF) shl 8)
            val calculatedCrc = HealthProtocol.crc16(
                bytes,
                dataOffset = pos + 2,
                length = HealthProtocol.HEADER_LEN - 2 + payloadLen
            )

            val raw = bytes.copyOfRange(pos, pos + frameLen)
            if (receivedCrc != calculatedCrc) {
                events += DecoderEvent.DecodeError(
                    "CRC 校验失败：收到 %04X，计算 %04X".format(receivedCrc, calculatedCrc)
                )
            } else if (version != HealthProtocol.VERSION) {
                events += DecoderEvent.DecodeError("不支持的协议版本：$version")
            } else {
                val payload = bytes.copyOfRange(
                    pos + HealthProtocol.HEADER_LEN,
                    pos + HealthProtocol.HEADER_LEN + payloadLen
                )
                events += DecoderEvent.FrameReceived(
                    ProtocolFrame(version, type, seq, payload),
                    raw
                )
            }

            pos += frameLen
        }

        pending.reset()
        if (pos < bytes.size) {
            pending.write(bytes, pos, bytes.size - pos)
        }

        return events
    }

    fun reset() {
        pending.reset()
    }

    private fun indexOfByte(data: ByteArray, target: Byte, start: Int): Int {
        for (i in start until data.size) {
            if (data[i] == target) return i
        }
        return -1
    }

    private companion object {
        const val MAX_TEXT_BUFFER = 2048
    }
}

/* STM32 Health DebugWeb v2
 * 与当前固件对齐：AA55 / VER01 / 小端 / CRC16-MODBUS，并兼容文本 JSON 行。
 */
(() => {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const STORAGE_PREFIX = 'health-lab-v2:';
  const MAX_FRAME_LOG = 120;
  const MAX_TERM_LINES = 1400;
  const MAX_WAVE_SAMPLES = 600;

  const TYPE = Object.freeze({
    HELLO: 0x01, PING: 0x02, PONG: 0x03,
    ENV: 0x10, VITALS: 0x11, WAVE: 0x12, PARAMS: 0x13,
    COMMAND: 0x20, WIFI_PROV: 0x21, WIFI_STATUS: 0x22, ACK: 0x7f
  });

  const TYPE_NAMES = {
    0x01: ['HELLO', 'cyan'], 0x02: ['PING', 'blue'], 0x03: ['PONG', 'green'],
    0x10: ['ENV_DATA', 'green'], 0x11: ['VITALS_DATA', 'pink'],
    0x12: ['WAVE_DATA', 'pink'], 0x13: ['PARAMS', 'purple'],
    0x20: ['COMMAND', 'amber'], 0x21: ['WIFI_PROV', 'purple'],
    0x22: ['WIFI_STATUS', 'amber'], 0x7f: ['ACK', 'cyan']
  };

  const WIFI_CODES = {
    0: '成功 / 已接收', 1: '配网帧格式错误', 2: 'SSID 长度或编码不合法',
    3: '密码长度或格式不合法', 4: '设备配网状态机未就绪', 5: '连接 WiFi 超时',
    6: 'WiFi 认证失败 / 密码错误', 7: '未找到目标 WiFi（检查 2.4GHz）',
    8: 'ESP-AT 指令执行失败', 9: '凭据保存失败', 127: '未知错误'
  };

  const CMD = Object.freeze({ SET_TIME: 0x01 });
  const TIME_ACK_CODES = {
    0: '设置成功',
    1: '时间帧格式错误',
    2: '时间超出 RTC 支持范围',
    3: '设备不支持该子命令'
  };

  const QUICK_COMMANDS = [
    'help', 'info', 'page dash', 'esp8266 status', 'esp8266 getip',
    'esp8266 weather update', 'aht20 read', 'max status', 'rtc show',
    'adc read', 'alarm status', 'reboot'
  ];

  const COMMAND_GROUPS = [
    {
      group: '系统 / UI',
      items: [
        ['help', '列出全部 Shell 命令，或 help <cmd>'],
        ['cmds', '列出已注册命令'],
        ['info', '串口打印系统信息并切到 INFO 页'],
        ['page dash', '切换到健康仪表页（1/4）'],
        ['page clock', '切换到时钟页（2/4）'],
        ['page esp', '切换到 ESP8266 链路页（3/4）'],
        ['page info', '切换到系统信息页（4/4）'],
        ['reboot', '立即重启 STM32'],
        ['clear', '清空 Shell 屏幕'],
        ['keys', '列出 Shell 按键 / 快捷键'],
        ['vars', '列出 Shell 变量']
      ]
    },
    {
      group: 'ESP8266 / WiFi / 天气',
      items: [
        ['esp8266 help', '查看 ESP8266 全部子命令'],
        ['esp8266 test', '发送 AT 检查模块存活'],
        ['esp8266 status', 'AT+CWSTATE? 查询连接状态'],
        ['esp8266 info', 'AT+GMR 查询 AT 固件版本'],
        ['esp8266 getip', '查询 STA IP / 网关 / 掩码'],
        ['esp8266 ap', '查询全部接口 IP'],
        ['esp8266 rssi', '查询当前 AP 信道与 RSSI'],
        ['esp8266 scan', '扫描附近 AP（AT+CWLAP）'],
        ['esp8266 connect "<SSID>" "<PWD>"', '连接 WiFi 并保存凭据'],
        ['esp8266 disconnect', '断开当前 WiFi'],
        ['esp8266 provision', '手动开启 HM-SETUP 配网热点'],
        ['esp8266 mode 1', '1=STA，2=AP，3=STA+AP'],
        ['esp8266 dhcp on', '开启 DHCP（off 关闭）'],
        ['esp8266 echo off', '关闭 AT 回显（on 开启）'],
        ['esp8266 weather', '查看天气缓存 / 定位状态'],
        ['esp8266 weather update', '立即通过 Open-Meteo 更新天气'],
        ['esp8266 weather locate', '重新执行 IP 城市级定位'],
        ['esp8266 weather loc <lat> <lon>', '手动指定经纬度，本次关闭自动定位'],
        ['esp8266 weather auto on', '重新允许联网后自动 IP 定位'],
        ['esp8266 send AT+CWLAP', '发送任意原始 AT 指令'],
        ['esp8266 cmd AT+CIPSEND=0 12', '把剩余参数拼成完整 AT 命令']
      ]
    },
    {
      group: '传感器 / RTC / ADC',
      items: [
        ['aht20 read', '读取温度、湿度'],
        ['aht20 init', '重新初始化 AHT20（I2C2）'],
        ['aht20 raw', '读取 20-bit 原始湿度/温度'],
        ['aht20 reset', '软复位 AHT20'],
        ['max status', '查看 MAX30102 状态、接触与错误计数'],
        ['max on', '打开周期 HR/SpO2 打印'],
        ['max off', '关闭连续打印'],
        ['max start', '重新初始化并开始采样'],
        ['max stop', '停止采样并进入省电'],
        ['rtc show', '读取当前日期、时间、星期'],
        ['rtc set <YYYY> <MM> <DD> <HH> <mm> <SS>', '设置 RTC 时间（24h）'],
        ['adc read', '单次读取 NTC 与电池分压'],
        ['adc loop 20', '每 500ms 连续读取，可 Ctrl+C 中断'],
        ['adc ntc', '只查看 NTC 电阻与温度'],
        ['adc bat', '只查看电池电压与充电状态']
      ]
    },
    {
      group: '报警 / 按键测试',
      items: [
        ['alarm status', '读取红/黄 LED 与蜂鸣器电平'],
        ['alarm red on', '红灯开（off / toggle）'],
        ['alarm yellow toggle', '黄灯翻转'],
        ['alarm beep on', '蜂鸣器开（off / toggle）'],
        ['alarm beep 200', '蜂鸣 200ms，可 Ctrl+C 中断'],
        ['alarm all off', '关闭全部报警输出'],
        ['keytest', '进入 30 秒按键测试，Ctrl+C 退出']
      ]
    }
  ];

  const state = {
    ws: null,
    bridgeOnline: false,
    tcpState: 'offline',
    serialTransport: 'server',
    serialOpen: false,
    serverSerialAvailable: null,
    serialTransportUserChanged: false,
    webSerial: { port: null, reader: null, writer: null, running: false },
    clientSeq: 0,
    stats: { rxBytes: 0, txBytes: 0, frames: 0, textLines: 0, crcErrors: 0, byType: {} },
    pingAt: new Map(),
    data: {
      hr: null, spo2: null, body: null, temp: null, hum: null,
      valid: null, bodyValid: false, contact: false,
      envTime: 0, vitalsTime: 0, jsonTime: 0, lastSeq: null, device: ''
    },
    wave: { samples: [], rate: 50, channel: 0, format: 1, batches: 0 },
    term: { current: null, line: null, history: [], historyIndex: -1 },
    provSeq: null,
    demoTimer: null,
    demoSeq: 0
  };

  // ---------- 通用 ----------

  function storageGet(key, fallback) {
    try { return localStorage.getItem(STORAGE_PREFIX + key) ?? fallback; }
    catch (_) { return fallback; }
  }
  function storageSet(key, value) {
    try { localStorage.setItem(STORAGE_PREFIX + key, value); } catch (_) {}
  }
  function nowTime() {
    return new Date().toLocaleTimeString('zh-CN', { hour12: false });
  }
  function escapeHtml(value) {
    const div = document.createElement('div');
    div.textContent = String(value ?? '');
    return div.innerHTML;
  }
  function clamp(value, min, max) {
    return Math.max(min, Math.min(max, value));
  }
  function finite(value) {
    const n = Number(value);
    return Number.isFinite(n) ? n : null;
  }
  function formatFixed(value, digits = 1) {
    if (value === null || value === undefined || !Number.isFinite(value)) return '--';
    return Number(value).toFixed(digits).replace(/\.0+$/, '');
  }
  function bytesToHex(bytes, limit = 0) {
    if (!bytes) return '';
    const view = limit && bytes.length > limit ? bytes.subarray(0, limit) : bytes;
    return Array.from(view).map((b) => b.toString(16).toUpperCase().padStart(2, '0')).join(' ');
  }
  function hexToBytes(hex) {
    const clean = String(hex || '').replace(/0x/gi, '').replace(/[\s,;:_-]+/g, '');
    if (!clean) return new Uint8Array(0);
    if (clean.length % 2 !== 0 || !/^[0-9a-fA-F]+$/.test(clean)) {
      throw new Error('HEX 必须由偶数个十六进制字符组成');
    }
    const out = new Uint8Array(clean.length / 2);
    for (let i = 0; i < out.length; i++) out[i] = parseInt(clean.slice(i * 2, i * 2 + 2), 16);
    return out;
  }
  function bytesToBase64(bytes) {
    let binary = '';
    const chunk = 0x8000;
    for (let i = 0; i < bytes.length; i += chunk) {
      binary += String.fromCharCode.apply(null, bytes.subarray(i, i + chunk));
    }
    return btoa(binary);
  }
  function base64ToBytes(b64) {
    const binary = atob(String(b64 || ''));
    const out = new Uint8Array(binary.length);
    for (let i = 0; i < binary.length; i++) out[i] = binary.charCodeAt(i);
    return out;
  }
  function nextSeq() {
    state.clientSeq = (state.clientSeq + 1) & 0xff;
    return state.clientSeq;
  }

  // ---------- 协议：CRC / 组帧 / 流式解帧 ----------

  function crc16Modbus(bytes, start = 0, end = bytes.length) {
    let crc = 0xffff;
    for (let i = start; i < end; i++) {
      crc ^= bytes[i];
      for (let bit = 0; bit < 8; bit++) {
        if (crc & 1) crc = (crc >> 1) ^ 0xa001;
        else crc >>= 1;
      }
    }
    return crc & 0xffff;
  }

  function buildFrame(type, payload = new Uint8Array(0), seq = 0) {
    const p = payload instanceof Uint8Array ? payload : new Uint8Array(payload);
    if (p.length > 110) throw new Error('负载超过固件 HP_MAX_PAYLOAD_LEN=110B');

    const frame = new Uint8Array(7 + p.length + 2);
    frame[0] = 0xaa;
    frame[1] = 0x55;
    frame[2] = 0x01;
    frame[3] = type & 0xff;
    frame[4] = seq & 0xff;
    frame[5] = p.length & 0xff;
    frame[6] = (p.length >> 8) & 0xff;
    frame.set(p, 7);

    const crc = crc16Modbus(frame, 2, 7 + p.length);
    frame[7 + p.length] = crc & 0xff;
    frame[8 + p.length] = (crc >> 8) & 0xff;
    return frame;
  }

  class FrameParser {
    constructor(onFrame, onText) {
      this.onFrame = onFrame;
      this.onText = onText;
      this.reset();
    }
    reset() {
      this.phase = 0; // 0 wait AA, 1 wait 55, 2 body, 3 discard oversized
      this.body = [];
      this.payloadLen = 0;
      this.totalLen = 0;
      this.discard = 0;
      this.text = [];
    }
    appendText(byte) {
      if (byte === 0x0a || byte === 0x0d) {
        if (this.text.length) {
          const line = new TextDecoder('utf-8').decode(Uint8Array.from(this.text));
          this.onText?.(line);
          this.text = [];
        }
      } else if (this.text.length < 300) {
        this.text.push(byte);
      }
    }
    feed(input) {
      const data = input instanceof Uint8Array ? input : new Uint8Array(input);

      for (const byte of data) {
        if (this.phase === 0) {
          if (byte === 0xaa) this.phase = 1;
          else this.appendText(byte);
          continue;
        }

        if (this.phase === 1) {
          if (byte === 0x55) {
            this.phase = 2;
            this.body = [];
            this.payloadLen = 0;
            this.totalLen = 0;
            this.text = [];
          } else if (byte === 0xaa) {
            // 保持等待 0x55
          } else {
            this.phase = 0;
            this.appendText(0xaa);
            this.appendText(byte);
          }
          continue;
        }

        if (this.phase === 3) {
          if (this.discard > 0) this.discard--;
          if (this.discard === 0) this.reset();
          continue;
        }

        this.body.push(byte);
        const idx = this.body.length;

        if (idx === 5) {
          this.payloadLen = this.body[3] | (this.body[4] << 8);
          if (this.payloadLen > 1024) {
            this.totalLen = 5 + this.payloadLen + 2;
            this.discard = this.totalLen - idx;
            this.phase = 3;
            continue;
          }
          this.totalLen = 5 + this.payloadLen + 2;
        }

        if (this.totalLen && idx >= this.totalLen) {
          const body = Uint8Array.from(this.body);
          const dataLen = 5 + this.payloadLen;
          const recvCrc = body[dataLen] | (body[dataLen + 1] << 8);
          const calcCrc = crc16Modbus(body, 0, dataLen);

          if (recvCrc === calcCrc && body[0] === 0x01) {
            this.onFrame?.({
              version: body[0],
              type: body[1],
              seq: body[2],
              len: this.payloadLen,
              payload: body.slice(5, 5 + this.payloadLen),
              raw: Uint8Array.from([0xaa, 0x55, ...body])
            });
          } else {
            this.onFrame?.({ crcError: true, raw: Uint8Array.from([0xaa, 0x55, ...body]) });
          }
          this.reset();
        }
      }
    }
  }

  // ---------- 数据渲染 ----------

  function typeName(type) {
    return TYPE_NAMES[type]?.[0] || `0x${type.toString(16).toUpperCase().padStart(2, '0')}`;
  }
  function typeTone(type) {
    return TYPE_NAMES[type]?.[1] || 'muted';
  }

  function setPill(elementId, textId, cls, text) {
    const pill = $(elementId);
    pill.classList.remove('ok', 'busy', 'err');
    if (cls) pill.classList.add(cls);
    if (textId) $(textId).textContent = text;
  }

  function setTag(id, text, tone = 'muted') {
    const el = $(id);
    el.textContent = text;
    el.className = `tag ${tone}`;
  }

  function renderData() {
    const d = state.data;
    $('hrValue').textContent = formatFixed(d.hr, 0);
    $('spo2Value').textContent = formatFixed(d.spo2, 0);
    $('bodyValue').textContent = formatFixed(d.body, 1);
    $('tempValue').textContent = formatFixed(d.temp, 2);
    $('humValue').textContent = formatFixed(d.hum, 1);
    $('contactValue').textContent = d.contact ? '手指接触' : '未接触';
    $('flagsValue').textContent =
      `MEAS:${d.valid === null ? '-' : d.valid ? '1' : '0'} BODY:${d.bodyValid ? '1' : '0'} TOUCH:${d.contact ? '1' : '0'}`;

    if (d.valid === true) setTag('validBadge', '测量有效', 'green');
    else if (d.valid === false) setTag('validBadge', '测量无效 / 无手指', 'amber');
    else setTag('validBadge', '等待数据', 'muted');

    $('envTime').textContent = d.envTime ? new Date(d.envTime).toLocaleTimeString('zh-CN', { hour12: false }) : '--';
    $('vitalsTime').textContent = d.vitalsTime ? new Date(d.vitalsTime).toLocaleTimeString('zh-CN', { hour12: false }) : '--';
    $('jsonTime').textContent = d.jsonTime ? new Date(d.jsonTime).toLocaleTimeString('zh-CN', { hour12: false }) : '--';
    if (d.lastSeq !== null) $('lastSeq').textContent = String(d.lastSeq);
    if (d.device) $('deviceName').textContent = d.device;
  }

  function updateTcpByteStats() {
    $('tcpBytes').textContent = `${formatByteCount(state.stats.rxBytes)} / ${formatByteCount(state.stats.txBytes)}`;
    $('frameStats').textContent =
      `${state.stats.frames} 帧 · ${state.stats.textLines} 文本 · CRC ${state.stats.crcErrors}`;
    // 帧类型统计显示在 frameStats；waveFormat 保留波形格式（U32/I16）。
  }

  function formatByteCount(n) {
    if (n < 1024) return `${n}B`;
    if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)}K`;
    return `${(n / 1024 / 1024).toFixed(2)}M`;
  }

  // ---------- 帧监视器 ----------

  function addFrameItem(kind, title, summary, hex) {
    const list = $('frameList');
    const empty = list.querySelector('.frame-empty');
    if (empty) empty.remove();

    const item = document.createElement('div');
    item.className = `frame-item ${kind}`;

    const top = document.createElement('div');
    top.className = 'frame-top';
    top.innerHTML =
      `<span class="frame-dir">${kind === 'tx' ? 'TX →' : kind === 'rx' ? '← RX' : kind === 'err' ? 'ERR' : 'SYS'}</span>` +
      `<span class="tag ${kind === 'tx' ? 'blue' : kind === 'rx' ? 'cyan' : kind === 'err' ? 'pink' : 'amber'}">${escapeHtml(title)}</span>` +
      `<span class="frame-time">${nowTime()}</span>`;

    const body = document.createElement('div');
    body.className = 'frame-summary';
    body.textContent = summary || '';

    item.append(top, body);

    if (hex) {
      const hexNode = document.createElement('div');
      hexNode.className = 'frame-hex';
      hexNode.textContent = hex;
      item.appendChild(hexNode);
    }

    list.appendChild(item);
    while (list.childElementCount > MAX_FRAME_LOG) list.removeChild(list.firstElementChild);
    list.scrollTop = list.scrollHeight;
  }

  function decodeEnv(payload) {
    if (payload.length !== 5) return `ENV 长度异常 ${payload.length}B（应为 5）`;
    const dv = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
    const valid = (payload[0] & 1) !== 0;
    const temp = dv.getInt16(1, true) / 100;
    const hum = dv.getUint16(3, true) / 100;

    state.data.temp = temp;
    state.data.hum = hum;
    state.data.envTime = Date.now();
    renderData();

    return `状态=${valid ? '有效' : '无效'} 温度=${temp.toFixed(2)}°C 湿度=${hum.toFixed(2)}%`;
  }

  function decodeVitals(payload) {
    if (payload.length !== 7) return `VITALS 长度异常 ${payload.length}B（应为 7）`;
    const dv = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
    const status = payload[0];
    const valid = (status & 0x01) !== 0;
    const bodyValid = (status & 0x02) !== 0;
    const contact = (status & 0x04) !== 0;
    const hr = dv.getUint16(1, true) / 100;
    const spo2 = dv.getUint16(3, true) / 100;
    const body = dv.getInt16(5, true) / 100;

    state.data.valid = valid;
    state.data.bodyValid = bodyValid;
    state.data.contact = contact;
    state.data.hr = valid ? hr : null;
    state.data.spo2 = valid ? spo2 : null;
    state.data.body = bodyValid ? body : null;
    state.data.vitalsTime = Date.now();
    renderData();

    return `HR=${valid ? hr.toFixed(0) : '--'} SpO₂=${valid ? spo2.toFixed(0) : '--'} ` +
      `体温=${bodyValid ? body.toFixed(2) : '--'}°C 接触=${contact ? '是' : '否'}`;
  }

  function decodeWave(payload) {
    if (payload.length < 4) return 'WAVE 头部过短';
    const dv = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
    const channel = payload[0];
    const format = payload[1];
    const rate = dv.getUint16(2, true);
    const bodyLen = payload.length - 4;
    const samples = [];

    if (format === 1) {
      const count = Math.floor(bodyLen / 4);
      for (let i = 0; i < count; i++) samples.push(dv.getUint32(4 + i * 4, true));
    } else if (format === 0) {
      const count = Math.floor(bodyLen / 2);
      for (let i = 0; i < count; i++) samples.push(dv.getInt16(4 + i * 2, true));
    }

    state.wave.channel = channel;
    state.wave.format = format;
    state.wave.rate = rate;
    state.wave.batches++;
    state.wave.samples.push(...samples);
    if (state.wave.samples.length > MAX_WAVE_SAMPLES) {
      state.wave.samples.splice(0, state.wave.samples.length - MAX_WAVE_SAMPLES);
    }

    $('waveChannel').textContent = channel === 0 ? 'IR0' : `CH${channel}`;
    $('waveRate').textContent = `${rate} Hz`;
    $('waveFormat').textContent = format === 1 ? 'U32 LE' : format === 0 ? 'I16 LE' : `FMT${format}`;
    $('waveCount').textContent = `${samples.length} PT/帧`;
    $('waveBatches').textContent = String(state.wave.batches);
    $('waveBuffered').textContent = String(state.wave.samples.length);
    drawWave();

    return `CH${channel} fmt=${format} ${rate}Hz · ${samples.length} 点 · ${bytesToHex(payload.subarray(0, 12))}${payload.length > 12 ? ' …' : ''}`;
  }

  function decodeWifiStatus(payload) {
    if (payload.length < 2) return 'WIFI_STATUS 长度不足';
    const stateCode = payload[0];
    const code = payload[1];
    const ip = payload.length >= 6 ? `${payload[2]}.${payload[3]}.${payload[4]}.${payload[5]}` : '';
    const stateText = { 1: '连接中', 2: '已连接', 3: '失败' }[stateCode] || `未知状态 ${stateCode}`;
    addProvEvent(
      stateCode === 2 ? 'ok' : stateCode === 3 ? 'err' : 'wait',
      `WIFI_STATUS：${stateText}（code=${code} ${WIFI_CODES[code] || '未知码'}）${ip ? ` · IP ${ip}` : ''}`
    );
    return `state=${stateCode} code=${code}${ip ? ` ip=${ip}` : ''}`;
  }

  function decodeAck(payload, frame) {
    if (payload.length < 2) return `ACK seq=${frame.seq}`;
    const requestType = payload[0];
    const code = payload[1];
    const codeName = requestType === TYPE.WIFI_PROV
      ? (WIFI_CODES[code] || '未知码')
      : requestType === TYPE.COMMAND
        ? (TIME_ACK_CODES[code] || '未知结果码')
        : '';
    const text = `ACK(${typeName(requestType)}) code=${code}${codeName ? ` · ${codeName}` : ''}`;

    if (requestType === TYPE.WIFI_PROV) {
      addProvEvent(code === 0 ? 'ok' : 'err', `设备 ACK：${WIFI_CODES[code] || `code=${code}`}（SEQ ${frame.seq}）`);
    }
    if (requestType === TYPE.COMMAND) {
      const hint = $('timeSyncHint');
      if (hint) {
        hint.textContent = `设备回应校时结果：${TIME_ACK_CODES[code] || `code=${code}`}（SEQ ${frame.seq}）`;
        hint.classList.toggle('warn-note', code !== 0);
      }
    }
    if (requestType === TYPE.PING && state.pingAt.has(frame.seq)) {
      const rtt = Math.round(performance.now() - state.pingAt.get(frame.seq));
      $('rttValue').textContent = `${rtt} ms`;
      state.pingAt.delete(frame.seq);
    }
    return text;
  }

  function handleBinaryFrame(frame) {
    if (frame.crcError) {
      state.stats.crcErrors++;
      addFrameItem('err', 'CRC/VER', '收到校验失败或版本错误的帧', bytesToHex(frame.raw, 48));
      updateTcpByteStats();
      return;
    }

    state.stats.frames++;
    state.stats.byType[frame.type] = (state.stats.byType[frame.type] || 0) + 1;
    state.data.lastSeq = frame.seq;

    let summary = `len=${frame.len}B`;
    switch (frame.type) {
      case TYPE.HELLO: {
        const name = new TextDecoder('utf-8').decode(frame.payload).replace(/[^\x20-\x7e]/g, '');
        state.data.device = name || '未知设备';
        summary = `设备上线：${name || '(空)'}`;
        break;
      }
      case TYPE.PING: summary = 'PING 请求'; break;
      case TYPE.PONG: summary = 'PONG 响应'; break;
      case TYPE.ENV: summary = decodeEnv(frame.payload); break;
      case TYPE.VITALS: summary = decodeVitals(frame.payload); break;
      case TYPE.WAVE: summary = decodeWave(frame.payload); break;
      case TYPE.WIFI_STATUS: summary = decodeWifiStatus(frame.payload); break;
      case TYPE.ACK: summary = decodeAck(frame.payload, frame); break;
      case TYPE.WIFI_PROV: summary = `WIFI_PROV 负载 ${frame.len}B（通常由网页/App 下发）`; break;
      case TYPE.PARAMS: summary = `PARAMS ${frame.len}B：${bytesToHex(frame.payload, 24)}`; break;
      case TYPE.COMMAND: summary = `COMMAND ${frame.len}B：${bytesToHex(frame.payload, 24)}`; break;
      default: summary = `${frame.len}B：${bytesToHex(frame.payload, 24)}`;
    }

    addFrameItem(
      'rx',
      `${typeName(frame.type)} · SEQ ${frame.seq}`,
      summary,
      bytesToHex(frame.raw)
    );
    updateTcpByteStats();
    renderData();
  }

  function handleTextLine(line) {
    state.stats.textLines++;
    let parsed = null;
    try { parsed = JSON.parse(line); } catch (_) { parsed = null; }

    if (parsed && typeof parsed === 'object') {
      const valid = parsed.valid === undefined ? true : Number(parsed.valid) === 1;
      const bodyValid = Number(parsed.body_valid) === 1;
      state.data.jsonTime = Date.now();
      state.data.contact = Number(parsed.contact) === 1;
      state.data.valid = valid;
      state.data.bodyValid = bodyValid;
      state.data.hr = valid ? finite(parsed.hr) : null;
      state.data.spo2 = valid ? finite(parsed.spo2) : null;
      state.data.body = bodyValid ? finite(parsed.body_temp) : null;
      state.data.temp = finite(parsed.env_temp);
      state.data.hum = finite(parsed.humidity);
      renderData();

      const rxSeq = parsed.rx_seq !== undefined ? ` · RX_SEQ ${parsed.rx_seq}` : '';
      addFrameItem('rx', `JSON${rxSeq}`, line, '');
    } else {
      addFrameItem('rx', 'TEXT', line, '');
    }
    updateTcpByteStats();
  }

  const protocolParser = new FrameParser(handleBinaryFrame, handleTextLine);

  // ---------- 波形 Canvas ----------

  function drawWave() {
    const canvas = $('waveCanvas');
    const ctx = canvas.getContext('2d');
    const rect = canvas.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const width = Math.max(240, rect.width);
    const height = 156;

    if (canvas.width !== Math.round(width * dpr)) {
      canvas.width = Math.round(width * dpr);
      canvas.height = Math.round(height * dpr);
    }
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, width, height);

    const samples = state.wave.samples.slice(-260);
    if (samples.length < 2) {
      ctx.fillStyle = 'rgba(127,158,168,.72)';
      ctx.font = '12px ui-monospace, Consolas, monospace';
      ctx.textAlign = 'center';
      ctx.fillText('等待 WAVE_DATA (0x12) …', width / 2, height / 2);
      return;
    }

    let min = Infinity;
    let max = -Infinity;
    for (const v of samples) {
      if (v < min) min = v;
      if (v > max) max = v;
    }
    if (max - min < 8) {
      const mid = (max + min) / 2;
      min = mid - 4;
      max = mid + 4;
    }
    const pad = 14;
    const range = max - min;
    const xStep = width / (samples.length - 1);
    const y = (v) => pad + (height - pad * 2) * (1 - (v - min) / range);

    ctx.beginPath();
    samples.forEach((v, i) => {
      const x = i * xStep;
      const yy = y(v);
      if (i === 0) ctx.moveTo(x, yy);
      else ctx.lineTo(x, yy);
    });
    ctx.strokeStyle = '#ff4d7d';
    ctx.lineWidth = 1.8;
    ctx.shadowColor = 'rgba(255,77,125,.55)';
    ctx.shadowBlur = 8;
    ctx.stroke();
    ctx.shadowBlur = 0;

    const lastX = (samples.length - 1) * xStep;
    const lastY = y(samples[samples.length - 1]);
    ctx.beginPath();
    ctx.arc(lastX, lastY, 3, 0, Math.PI * 2);
    ctx.fillStyle = '#ffd1de';
    ctx.fill();
  }

  window.addEventListener('resize', drawWave);

  // ---------- 服务 WebSocket / TCP ----------

  function setBridge(online, text) {
    state.bridgeOnline = online;
    setPill('bridgePill', 'bridgeText', online ? 'ok' : 'err', text);
  }

  function setTcpState(mode, detail) {
    state.tcpState = mode;
    const map = {
      offline: ['', 'TCP 未连接', '未连接'],
      connecting: ['busy', 'TCP 连接中', '连接中'],
      online: ['ok', 'TCP 已连接', '已连接'],
      error: ['err', 'TCP 错误', '连接错误'],
      demo: ['busy', '演示数据', '演示模式']
    };
    const [cls, pill, title] = map[mode] || map.offline;
    setPill('tcpPill', 'tcpPillText', cls, pill);
    $('tcpDot').className = `state-dot ${cls}`;
    $('tcpStateText').textContent = title;
    if (detail) $('tcpDetail').textContent = detail;

    const connected = mode === 'online';
    $('tcpConnectBtn').textContent = connected || mode === 'connecting' ? '断开连接' : '连接设备';
    $('helloBtn').disabled = !connected;
    $('pingBtn').disabled = !connected;
    const timeSyncBtn = $('timeSyncBtn');
    if (timeSyncBtn) timeSyncBtn.disabled = !connected;
    // 配网按钮保持可点：未连接时点击会在时间线给出切换 HM-SETUP 热点的操作指引。
  }

  function connectBridge() {
    if (location.protocol === 'file:') {
      $('fileBanner').hidden = false;
      setBridge(false, '请通过 server.py 打开');
      return;
    }

    const url = `${location.protocol === 'https:' ? 'wss:' : 'ws:'}//${location.host}/ws`;
    let ws;
    try {
      ws = new WebSocket(url);
    } catch (_) {
      setBridge(false, '服务连接失败');
      setTimeout(connectBridge, 1800);
      return;
    }
    state.ws = ws;
    setBridge(false, '调试服务连接中…');

    ws.onopen = () => {
      setBridge(true, 'Python 服务已连接');
      ws.send(JSON.stringify({ type: 'serial_list' }));
    };
    ws.onmessage = (event) => {
      let msg;
      try { msg = JSON.parse(event.data); }
      catch (_) { return; }
      handleServerMessage(msg);
    };
    ws.onclose = () => {
      setBridge(false, '服务断开，重连中…');
      setTcpState('offline', '本机 Python 调试服务已断开。');
      setSerialState('closed', '服务 WebSocket 已断开。');
      state.serialOpen = false;
      setTimeout(connectBridge, 1500);
    };
    ws.onerror = () => { try { ws.close(); } catch (_) {} };
  }

  function sendBridge(payload) {
    if (!state.ws || state.ws.readyState !== WebSocket.OPEN) {
      addFrameItem('err', 'BRIDGE', 'Python 服务未连接，请确认 server.py 正在运行。');
      return false;
    }
    state.ws.send(JSON.stringify(payload));
    return true;
  }

  function handleServerMessage(msg) {
    switch (msg.type) {
      case 'connecting':
        stopDemo(false);
        setTcpState('connecting', msg.message || '正在连接…');
        addFrameItem('sys', 'TCP', msg.message || 'connecting');
        break;
      case 'connected':
        setTcpState('online', msg.message || '已连接');
        addFrameItem('sys', 'TCP', msg.message || 'connected');
        break;
      case 'disconnected':
        if (state.tcpState !== 'demo') setTcpState('offline', msg.message || '连接已断开。');
        addFrameItem('sys', 'TCP', msg.message || 'disconnected');
        break;
      case 'error':
        if (state.tcpState === 'connecting') setTcpState('error', msg.message || '连接失败');
        addFrameItem('err', 'ERROR', msg.message || '未知错误');
        break;
      case 'tcp_data': {
        const bytes = base64ToBytes(msg.data_b64 || '');
        state.stats.rxBytes += bytes.length;
        protocolParser.feed(bytes);
        updateTcpByteStats();
        break;
      }
      case 'serial_ports':
        state.serverSerialAvailable = !!msg.available;
        populateServerPorts(msg.ports || []);
        updateSerialTransportUi();
        break;
      case 'serial_state':
        handleSerialServerState(msg);
        break;
      case 'serial_data': {
        const bytes = base64ToBytes(msg.data_b64 || '');
        serialWriteBytesToTerminal(bytes);
        break;
      }
      default:
        addFrameItem('sys', 'SERVER', JSON.stringify(msg));
    }
  }

  function sendTcpBytes(bytes, title, summary, options = {}) {
    if (state.tcpState !== 'online') {
      addFrameItem('err', 'TCP', '设备尚未连接，不能发送数据。');
      return false;
    }
    if (!bytes.length) return false;

    if (sendBridge({ type: 'send', data_b64: bytesToBase64(bytes) })) {
      state.stats.txBytes += bytes.length;
      const hex = options.maskHex ? '' : bytesToHex(bytes);
      addFrameItem('tx', title || 'RAW', summary || `${bytes.length}B`, hex);
      if (options.maskHex) {
        const list = $('frameList');
        const last = list.lastElementChild;
        if (last) {
          const hexNode = document.createElement('div');
          hexNode.className = 'frame-hex';
          hexNode.textContent = '配网帧 HEX 已隐藏，避免泄露 SSID / 密码';
          last.appendChild(hexNode);
        }
      }
      updateTcpByteStats();
      return true;
    }
    return false;
  }

  function sendFrameToDevice(type, payload, label) {
    const seq = nextSeq();
    const frame = buildFrame(type, payload, seq);

    if (type === TYPE.PING) state.pingAt.set(seq, performance.now());
    const names = {
      [TYPE.HELLO]: 'HELLO', [TYPE.PING]: 'PING', [TYPE.COMMAND]: 'COMMAND',
      [TYPE.WIFI_PROV]: 'WIFI_PROV'
    };
    return sendTcpBytes(
      frame,
      `${names[type] || typeName(type)} · SEQ ${seq}`,
      label || `payload ${payload.length}B`,
      { maskHex: type === TYPE.WIFI_PROV }
    );
  }

  function timezoneOffsetMinutes(timeZone, date = new Date()) {
    const parts = new Intl.DateTimeFormat('en-US', {
      timeZone,
      hour12: false,
      year: 'numeric',
      month: '2-digit',
      day: '2-digit',
      hour: '2-digit',
      minute: '2-digit',
      second: '2-digit'
    }).formatToParts(date).reduce((acc, part) => {
      if (part.type !== 'literal') acc[part.type] = part.value;
      return acc;
    }, {});

    const hour = Number(parts.hour) % 24;
    const zonedAsUtc = Date.UTC(
      Number(parts.year), Number(parts.month) - 1, Number(parts.day),
      hour, Number(parts.minute), Number(parts.second)
    );
    return Math.round((zonedAsUtc - date.getTime()) / 60000);
  }

  function formatUtcOffset(offsetMinutes) {
    const sign = offsetMinutes < 0 ? '-' : '+';
    const abs = Math.abs(offsetMinutes);
    const hours = Math.floor(abs / 60);
    const minutes = abs % 60;
    return `UTC${sign}${hours}${minutes ? `:${String(minutes).padStart(2, '0')}` : ''}`;
  }

  function updateTimeZoneHint() {
    const select = $('timeZoneSelect');
    const hint = $('timeSyncHint');
    if (!select || !hint) return;

    const offset = timezoneOffsetMinutes(select.value);
    const nowText = new Intl.DateTimeFormat('zh-CN', {
      timeZone: select.value,
      hour12: false,
      year: 'numeric', month: '2-digit', day: '2-digit',
      hour: '2-digit', minute: '2-digit', second: '2-digit'
    }).format(new Date());

    hint.classList.remove('warn-note');
    hint.textContent = `所选时区当前为 ${formatUtcOffset(offset)}，当地时间 ${nowText}。点击按钮会把电脑当前时刻按此时区写入 STM32 RTC。`;
  }

  function sendTimeSync() {
    const select = $('timeZoneSelect');
    if (!select) return false;

    const timeZone = select.value;
    const offsetMinutes = timezoneOffsetMinutes(timeZone);
    const epochSeconds = Math.floor(Date.now() / 1000);

    // [子命令 0x01][时区分钟 int16 LE][UTC 秒 uint32 LE]
    const payload = new Uint8Array(7);
    const view = new DataView(payload.buffer);
    view.setUint8(0, CMD.SET_TIME);
    view.setInt16(1, offsetMinutes, true);
    view.setUint32(3, epochSeconds >>> 0, true);

    const cityLabel = select.selectedOptions[0]?.textContent || timeZone;
    const hint = $('timeSyncHint');
    if (hint) {
      hint.classList.remove('warn-note');
      hint.textContent = `正在下发 ${cityLabel}（${formatUtcOffset(offsetMinutes)}）时间，等待设备 ACK…`;
    }

    return sendFrameToDevice(
      TYPE.COMMAND,
      payload,
      `SET_TIME ${cityLabel} · epoch=${epochSeconds}`
    );
  }

  function sendTcpText() {
    const input = $('tcpTextInput');
    const text = input.value;
    if (!text) return;

    const ending = $('tcpEnding').value;
    const suffix = { lf: '\n', crlf: '\r\n', cr: '\r', none: '' }[ending] ?? '\n';
    const bytes = new TextEncoder().encode(text + suffix);

    if (sendTcpBytes(bytes, 'TEXT', `${text}    [${ending.toUpperCase()}]`)) {
      input.value = '';
    }
  }

  // ---------- WiFi 配网 ----------

  function encodeWifiProvision(ssid, password) {
    const ssidBytes = new TextEncoder().encode(ssid);
    const pwdBytes = new TextEncoder().encode(password);
    if (!ssidBytes.length || ssidBytes.length > 32) throw new Error('SSID UTF-8 长度必须为 1~32 字节');
    if (pwdBytes.length > 63) throw new Error('密码不能超过 63 字节');
    if (pwdBytes.length > 0 && pwdBytes.length < 8) throw new Error('WPA/WPA2 密码至少 8 位；开放网络请留空');

    const payload = new Uint8Array(2 + ssidBytes.length + pwdBytes.length);
    payload[0] = ssidBytes.length;
    payload.set(ssidBytes, 1);
    payload[1 + ssidBytes.length] = pwdBytes.length;
    payload.set(pwdBytes, 2 + ssidBytes.length);
    return payload;
  }

  function updateProvPreview() {
    const ssid = $('provSsid').value.trim();
    const pwd = $('provPwd').value;
    const ssidLen = new TextEncoder().encode(ssid).length;
    const pwdLen = new TextEncoder().encode(pwd).length;

    let ssidError = '';
    if (!ssidLen) ssidError = 'SSID 不能为空';
    else if (ssidLen > 32) ssidError = `SSID 超长：${ssidLen} > 32 UTF-8 字节`;

    let pwdError = '';
    if (pwdLen > 63) pwdError = `密码超长：${pwdLen} > 63 字节`;
    else if (pwdLen > 0 && pwdLen < 8) pwdError = `密码过短：${pwdLen} 字节，WPA/WPA2 至少 8 位`;

    $('ssidBytes').textContent = ssidError || `${ssidLen} / 32 UTF-8 bytes`;
    $('pwdBytes').textContent = pwdError ||
      (pwdLen === 0 ? '0 / 63 · 开放网络（无密码）' : `${pwdLen} / 63 UTF-8 bytes`);
    $('ssidBytes').style.color = ssidError ? 'var(--red)' : 'var(--faint)';
    $('pwdBytes').style.color = pwdError ? 'var(--red)' : 'var(--faint)';

    if (ssidError || pwdError) {
      $('provPreview').textContent = `待修正：${ssidError || pwdError}`;
      return null;
    }

    const payload = encodeWifiProvision(ssid, pwd);
    // 不把密码展开成 HEX，避免旁观/录屏泄露。
    $('provPreview').textContent =
      `SSID ${ssidLen}B | PWD ${pwdLen}B | 总负载 ${payload.length}B（密码内容已隐藏）`;
    return payload;
  }

  function addProvEvent(kind, text) {
    const timeline = $('provTimeline');
    const empty = timeline.querySelector('.timeline-empty');
    if (empty) empty.remove();

    const item = document.createElement('div');
    item.className = `timeline-item ${kind}`;
    const time = document.createElement('time');
    time.textContent = nowTime();
    const body = document.createElement('div');
    body.textContent = text;
    item.append(time, body);
    timeline.appendChild(item);
    while (timeline.childElementCount > 30) timeline.removeChild(timeline.firstElementChild);
    timeline.scrollTop = timeline.scrollHeight;
  }

  function sendWifiProvision() {
    const payload = updateProvPreview();
    if (!payload) {
      addProvEvent('err', '凭据不合法，未发送。');
      return;
    }
    if (state.tcpState !== 'online') {
      addProvEvent('err', 'TCP 未连接。若设备处于 HM-SETUP 配网模式，请连接该热点后将目标改为 192.168.4.1:8080。');
      return;
    }

    state.provSeq = nextSeq();
    addProvEvent('wait', `发送 WIFI_PROV（SEQ ${state.provSeq}，${payload.length}B），等待 ACK…`);
    sendFrameToDevice(TYPE.WIFI_PROV, payload, `SSID 长度字段已编码，密码不在日志中显示`);
  }

  // ---------- 演示数据源（真实经过协议组帧/解帧） ----------

  function demoPayloads(tick) {
    const env = new Uint8Array(5);
    const envDv = new DataView(env.buffer);
    env[0] = 1;
    envDv.setInt16(1, Math.round((24.6 + Math.sin(tick / 5) * 0.7) * 100), true);
    envDv.setUint16(3, Math.round((48 + Math.cos(tick / 7) * 3) * 100), true);

    const vitals = new Uint8Array(7);
    const vDv = new DataView(vitals.buffer);
    const valid = tick % 10 !== 9;
    vitals[0] = valid ? 0x07 : 0x02;
    vDv.setUint16(1, Math.round((74 + Math.sin(tick / 3) * 4) * 100), true);
    vDv.setUint16(3, Math.round((98 + Math.sin(tick / 6) * 1) * 100), true);
    vDv.setInt16(5, Math.round((36.5 + Math.sin(tick / 8) * 0.25) * 100), true);

    const wave = new Uint8Array(44);
    const wDv = new DataView(wave.buffer);
    wave[0] = 0;
    wave[1] = 1;
    wDv.setUint16(2, 50, true);
    for (let i = 0; i < 10; i++) {
      const raw = 62000 + Math.round(Math.sin((tick * 10 + i) / 2.2) * 1800 + Math.sin(i * 1.7) * 600);
      wDv.setUint32(4 + i * 4, raw, true);
    }
    return { env, vitals, wave };
  }

  function demoTick() {
    state.demoSeq = (state.demoSeq + 1) & 0xff;
    const seq = state.demoSeq;
    const { env, vitals, wave } = demoPayloads(state.demoSeq);
    protocolParser.feed(buildFrame(TYPE.ENV, env, seq));
    protocolParser.feed(buildFrame(TYPE.VITALS, vitals, (seq + 1) & 0xff));
    protocolParser.feed(buildFrame(TYPE.WAVE, wave, (seq + 2) & 0xff));
  }

  function startDemo() {
    if (state.demoTimer !== null) return;
    if (state.tcpState === 'online' || state.tcpState === 'connecting') {
      sendBridge({ type: 'disconnect' });
    }
    setTcpState('demo', '本机生成 AA55 模拟帧，用于验证解析、波形和布局。');
    $('demoBtn').textContent = '停止演示';
    addFrameItem('sys', 'DEMO', '演示帧源已启动：ENV / VITALS / WAVE 各 1 帧/秒');
    demoTick();
    state.demoTimer = setInterval(demoTick, 1000);
  }

  function stopDemo(resetUi = true) {
    if (state.demoTimer === null) return;
    clearInterval(state.demoTimer);
    state.demoTimer = null;
    $('demoBtn').textContent = '演示数据';
    addFrameItem('sys', 'DEMO', '演示已停止');
    if (resetUi && state.tcpState === 'demo') setTcpState('offline', '演示模式已停止。');
  }

  // ---------- 串口终端 ----------

  function termEnsureLine() {
    if (!state.term.line) {
      const line = document.createElement('div');
      line.className = 'term-line';
      $('serialScreen').appendChild(line);
      state.term.line = line;
      state.term.current = '';
    }
    return state.term.line;
  }

  function termTrim() {
    const screen = $('serialScreen');
    while (screen.childElementCount > MAX_TERM_LINES) {
      screen.removeChild(screen.firstElementChild);
    }
  }

  function termScrollIfNeeded() {
    if (!$('termAutoScroll').checked) return;
    const screen = $('serialScreen');
    screen.scrollTop = screen.scrollHeight;
  }

  function termWrite(text) {
    const screen = $('serialScreen');
    const cleaned = String(text)
      .replace(/\x1b\][^\x07]*(?:\x07|\x1b\\)/g, '')
      .replace(/\x1b\[[0-?]*[ -/]*[@-~]/g, '')
      .replace(/\x1b[()][0-9A-Za-z]/g, '')
      .replace(/\r\n/g, '\n')
      .replace(/\r/g, '\u0001');

    for (const ch of cleaned) {
      if (ch === '\n') {
        const line = termEnsureLine();
        line.textContent = state.term.current;
        state.term.line = null;
        state.term.current = '';
      } else if (ch === '\u0001') {
        state.term.current = '';
        if (state.term.line) state.term.line.textContent = '';
      } else if (ch === '\b') {
        state.term.current = state.term.current.slice(0, -1);
        if (state.term.line) state.term.line.textContent = state.term.current;
      } else if (ch === '\t') {
        state.term.current += '        ';
      } else if (ch >= ' ' || ch === '\u00a0') {
        state.term.current += ch;
      }
    }

    if (state.term.line) state.term.line.textContent = state.term.current;
    termTrim();
    termScrollIfNeeded();
  }

  function termSystem(text, kind = 'term-sys') {
    if (state.term.line) {
      state.term.line.textContent = state.term.current;
      state.term.line = null;
      state.term.current = '';
    }
    const node = document.createElement('div');
    node.className = `term-line ${kind}`;
    node.textContent = `[${nowTime()}] ${text}`;
    $('serialScreen').appendChild(node);
    termTrim();
    termScrollIfNeeded();
  }

  function serialWriteBytesToTerminal(bytes) {
    if (!state.term.decoder) state.term.decoder = new TextDecoder('utf-8');
    termWrite(state.term.decoder.decode(bytes, { stream: true }));
  }

  function setSerialState(mode, message) {
    const open = mode === 'open';
    const opening = mode === 'opening';
    state.serialOpen = open;

    const pillCls = open ? 'ok' : opening ? 'busy' : mode === 'error' ? 'err' : '';
    setPill('serialPill', 'serialPillText', pillCls, open ? '串口已连接' : opening ? '串口打开中' : mode === 'error' ? '串口错误' : '串口未连接');
    setTag('serialStateTag', open ? 'CONNECTED' : opening ? 'OPENING' : mode === 'error' ? 'ERROR' : 'OFFLINE',
      open ? 'green' : opening ? 'amber' : mode === 'error' ? 'pink' : 'muted');

    $('serialConnectBtn').textContent = open || opening ? '断开串口' : '连接串口';
    $('serialSendBtn').disabled = !open;
    $('serialInput').disabled = !open;
    $('ctrlCBtn').disabled = !open;
    $('tabBtn').disabled = !open;

    if (message && mode === 'open') termSystem(message, 'term-sys');
    if (message && mode === 'closed') termSystem(message, 'term-muted');
    if (message && mode === 'error') termSystem(message, 'term-err');
  }

  function populateServerPorts(ports) {
    const select = $('serialPortSelect');
    const previous = storageGet('serialPort', '');
    select.replaceChildren();

    if (!ports.length) {
      const opt = document.createElement('option');
      opt.value = '';
      opt.textContent = state.serverSerialAvailable === false ? 'pyserial 未安装'
        : state.serverSerialAvailable === true ? '未发现串口设备'
        : '正在扫描串口…';
      select.appendChild(opt);
      return;
    }

    for (const port of ports) {
      const opt = document.createElement('option');
      opt.value = port.device;
      opt.textContent = port.description ? `${port.device} — ${port.description}` : port.device;
      select.appendChild(opt);
    }

    const preferred = previous || ports[0].device;
    if ([...select.options].some((o) => o.value === preferred)) select.value = preferred;
    storageSet('serialPort', select.value);
  }

  function updateSerialTransportUi() {
    const select = $('serialTransport');
    const webSupported = 'serial' in navigator;

    let webOption = select.querySelector('option[value="webserial"]');
    if (!webOption) {
      webOption = document.createElement('option');
      webOption.value = 'webserial';
      webOption.textContent = '浏览器 Web Serial';
      select.appendChild(webOption);
    }
    webOption.disabled = !webSupported;

    if (state.serialTransport === 'webserial' && !webSupported) {
      state.serialTransport = 'server';
    }
    if (!state.serialTransportUserChanged &&
        state.serverSerialAvailable === false &&
        state.serialTransport === 'server' &&
        webSupported) {
      state.serialTransport = 'webserial';
    }
    if (!state.serialTransportUserChanged &&
        state.serverSerialAvailable === true &&
        state.serialTransport === 'webserial') {
      state.serialTransport = 'server';
    }
    select.value = state.serialTransport;

    const serverMode = state.serialTransport === 'server';
    $('portWrap').style.display = serverMode ? '' : 'none';
    $('refreshPortsBtn').style.display = serverMode ? '' : 'none';

    const note = $('serialSupportNote');
    if (serverMode) {
      note.className = state.serverSerialAvailable ? 'note' : 'note warn-note';
      note.innerHTML = state.serverSerialAvailable
        ? '服务端串口由 <code>pyserial</code> 代理；手机/局域网浏览器也可通过运行 <code>server.py</code> 的电脑连接 USART1。'
        : 'Python 未检测到 <code>pyserial</code>。请在服务器电脑执行 <code>pip install pyserial</code> 后重启服务，或使用本机 Chrome/Edge 的 Web Serial。';
    } else {
      const secure = window.isSecureContext;
      note.className = secure ? 'note' : 'note warn-note';
      note.innerHTML = secure
        ? 'Web Serial 由浏览器直连 USB-TTL/板载串口，不经过 Python；需 Chrome/Edge，并在弹窗中选择 COM 口。'
        : '当前为局域网 HTTP 地址，浏览器通常禁用 Web Serial。请在服务器电脑打开 <code>http://localhost:8000/</code>，或使用 Python 服务端串口。';
    }
  }

  function handleSerialServerState(msg) {
    if (msg.port && $('serialPortSelect').value !== msg.port) {
      $('serialPortSelect').value = msg.port;
      storageSet('serialPort', msg.port);
    }
    if (msg.baud) {
      $('baudSelect').value = String(msg.baud);
      storageSet('baud', String(msg.baud));
    }
    setSerialState(msg.state || 'closed', msg.message || '');
    if (msg.state === 'open') state.term.decoder = new TextDecoder('utf-8');
  }

  async function webSerialConnect(baud) {
    if (!('serial' in navigator)) {
      setSerialState('error', '当前浏览器不支持 Web Serial，请使用 Chrome/Edge 或服务端串口。');
      return;
    }

    try {
      const port = await navigator.serial.requestPort();
      await port.open({ baudRate: baud, dataBits: 8, parity: 'none', stopBits: 1 });
      state.webSerial.port = port;
      state.webSerial.closing = false;
      state.webSerial.writer = port.writable.getWriter();
      state.term.decoder = new TextDecoder('utf-8');
      setSerialState('open', `Web Serial 已连接 @ ${baud} 8N1`);
      webSerialReadLoop(port);
    } catch (error) {
      setSerialState('error', `Web Serial 打开失败：${error.message || error}`);
    }
  }

  async function webSerialReadLoop(port) {
    while (port.readable && state.webSerial.port === port) {
      let reader;
      try {
        reader = port.readable.getReader();
        state.webSerial.reader = reader;
        while (true) {
          const { value, done } = await reader.read();
          if (done) break;
          if (value) serialWriteBytesToTerminal(value);
        }
      } catch (error) {
        if (!state.webSerial.closing) termSystem(`Web Serial 读取错误：${error.message || error}`, 'term-err');
      } finally {
        try { reader?.releaseLock(); } catch (_) {}
        state.webSerial.reader = null;
      }
      break;
    }

    if (!state.webSerial.closing && state.serialOpen) {
      state.webSerial.port = null;
      state.webSerial.writer = null;
      setSerialState('closed', 'Web Serial 设备已断开。');
    }
  }

  async function webSerialDisconnect() {
    const ws = state.webSerial;
    ws.closing = true;
    try { await ws.reader?.cancel(); } catch (_) {}
    try { ws.writer?.releaseLock(); } catch (_) {}
    try { await ws.port?.close(); } catch (_) {}
    ws.port = null;
    ws.writer = null;
    ws.reader = null;
    ws.closing = false;
    setSerialState('closed', 'Web Serial 已断开。');
  }

  function serialToggleConnection() {
    const baud = Number($('baudSelect').value) || 115200;
    storageSet('baud', String(baud));

    if (state.serialOpen) {
      if (state.serialTransport === 'server') {
        sendBridge({ type: 'serial_close' });
      } else {
        webSerialDisconnect();
      }
      return;
    }

    if (state.serialTransport === 'server') {
      const port = $('serialPortSelect').value;
      if (!port) {
        termSystem('没有可用串口；可点“刷新”，或改用 Web Serial。', 'term-err');
        return;
      }
      storageSet('serialPort', port);
      sendBridge({ type: 'serial_open', port, baud });
      setSerialState('opening', `正在打开 ${port}…`);
    } else {
      webSerialConnect(baud);
    }
  }

  async function serialSendBytes(bytes) {
    if (!state.serialOpen) {
      termSystem('串口尚未连接。', 'term-err');
      return false;
    }

    if (state.serialTransport === 'server') {
      return sendBridge({ type: 'serial_data', data_b64: bytesToBase64(bytes) });
    }

    try {
      await state.webSerial.writer.write(bytes);
      return true;
    } catch (error) {
      termSystem(`串口写入失败：${error.message || error}`, 'term-err');
      return false;
    }
  }

  function serialSendCommand(command) {
    const ending = $('serialEnding').value;
    const suffix = { cr: '\r', lf: '\n', crlf: '\r\n', none: '' }[ending] ?? '\r';
    const bytes = new TextEncoder().encode(command + suffix);

    serialSendBytes(bytes).then((ok) => {
      if (ok && $('localEcho').checked) {
        const node = document.createElement('div');
        node.className = 'term-line term-tx';
        node.textContent = `> ${command}`;
        $('serialScreen').appendChild(node);
        termScrollIfNeeded();
      }
    });

    if (command.trim()) {
      state.term.history.push(command);
      if (state.term.history.length > 80) state.term.history.shift();
    }
    state.term.historyIndex = state.term.history.length;
  }

  function fillSerialCommand(command) {
    const input = $('serialInput');
    input.value = command;
    input.focus();
    input.setSelectionRange(command.length, command.length);
  }

  // ---------- 命令库 ----------

  function renderCommandLibrary(filter = '') {
    const list = $('commandList');
    const keyword = filter.trim().toLowerCase();
    list.replaceChildren();

    for (const group of COMMAND_GROUPS) {
      const items = group.items.filter(([cmd, desc]) => {
        if (!keyword) return true;
        return `${cmd} ${desc} ${group.group}`.toLowerCase().includes(keyword);
      });
      if (!items.length) continue;

      const title = document.createElement('div');
      title.className = 'command-group-title';
      title.textContent = group.group.toUpperCase();
      list.appendChild(title);

      for (const [command, description] of items) {
        const btn = document.createElement('button');
        btn.type = 'button';
        btn.className = 'command-item';
        btn.innerHTML = `<code>${escapeHtml(command)}</code><small>${escapeHtml(description)}</small>`;
        btn.addEventListener('click', () => fillSerialCommand(command));
        list.appendChild(btn);
      }
    }

    if (!list.children.length) {
      const empty = document.createElement('div');
      empty.className = 'frame-empty';
      empty.textContent = '没有匹配命令，可在串口终端输入 help 获取固件实时列表。';
      list.appendChild(empty);
    }
  }

  function renderQuickCommands() {
    const row = $('quickCommands');
    row.replaceChildren();
    for (const command of QUICK_COMMANDS) {
      const chip = document.createElement('button');
      chip.type = 'button';
      chip.className = 'chip';
      chip.textContent = command;
      chip.title = '填入串口输入框';
      chip.addEventListener('click', () => fillSerialCommand(command));
      row.appendChild(chip);
    }
  }

  function updateWifiShellPreview() {
    const ssid = $('shellSsid').value.trim() || '<SSID>';
    const pwd = $('shellPwd').value || '<PWD>';
    const command = `esp8266 connect "${ssid}" "${pwd}"`;
    $('wifiShellPreview').textContent = command;
    return command;
  }

  function fillRtcNowCommand() {
    const d = new Date();
    const p2 = (n) => String(n).padStart(2, '0');
    const command = `rtc set ${d.getFullYear()} ${p2(d.getMonth() + 1)} ${p2(d.getDate())} ` +
      `${p2(d.getHours())} ${p2(d.getMinutes())} ${p2(d.getSeconds())}`;
    fillSerialCommand(command);
  }

  // ---------- APK / 服务信息 ----------

  function formatSize(size) {
    const n = Number(size);
    if (!Number.isFinite(n)) return '';
    if (n >= 1024 * 1024) return `${(n / 1024 / 1024).toFixed(2)} MB`;
    return `${(n / 1024).toFixed(1)} KB`;
  }

  async function loadServerInfo() {
    if (location.protocol === 'file:') {
      $('apkMeta').textContent = 'file:// 模式无法读取服务信息。';
      $('phoneUrl').textContent = location.href;
      updateSerialTransportUi();
      return;
    }

    try {
      const response = await fetch('/api/info', { cache: 'no-store' });
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
      const info = await response.json();

      state.serverSerialAvailable = !!info.serial?.available;
      populateServerPorts(info.serial?.ports || []);
      updateSerialTransportUi();

      const apk = info.apk || {};
      const link = $('apkLink');
      link.classList.remove('disabled');

      if (apk.available) {
        const modified = apk.modified ? apk.modified.replace('T', ' ') : '';
        const cacheBuster = encodeURIComponent(apk.modified || String(Date.now()));
        link.href = `${apk.url || '/app-debug.apk'}?v=${cacheBuster}`;
        link.download = apk.name || 'HealthMonitor.apk';
        $('apkTitle').textContent = apk.name || 'HealthMonitor.apk';
        $('apkMeta').textContent = `${apk.sizeText || formatSize(apk.size)} · 文件时间 ${modified}`;
      } else {
        link.classList.add('disabled');
        link.removeAttribute('href');
        $('apkMeta').textContent = '服务器未找到 APK，可使用 --apk 指定路径。';
      }

      let origin = location.origin;
      if (['localhost', '127.0.0.1'].includes(location.hostname) && info.lanIps?.length) {
        origin = `${location.protocol}//${info.lanIps[0]}:${location.port}`;
      }
      $('phoneUrl').textContent = `手机/局域网：${origin}/`;

      try {
        const updateResp = await fetch('/update.json', { cache: 'no-store' });
        if (updateResp.ok) {
          const update = await updateResp.json();
          $('apkVersionTag').textContent = update.versionName
            ? `v${update.versionName} (${update.versionCode})`
            : 'APK';
          if (update.notes && apk.available) {
            $('apkMeta').textContent += ` · ${update.notes}`;
          }
        }
      } catch (_) {}
    } catch (error) {
      state.serverSerialAvailable = false;
      updateSerialTransportUi();
      $('apkVersionTag').textContent = '服务不可用';
      $('apkMeta').textContent = `无法读取 /api/info：${error.message || error}`;
      $('phoneUrl').textContent = location.origin + '/';
    }
  }

  // ---------- 事件绑定 / 初始化 ----------

  function bindEvents() {
    const hostInput = $('hostInput');
    const portInput = $('portInput');
    hostInput.value = storageGet('espHost', '');
    portInput.value = storageGet('espPort', '8080');
    hostInput.addEventListener('input', () => storageSet('espHost', hostInput.value.trim()));
    portInput.addEventListener('input', () => storageSet('espPort', portInput.value.trim()));

    $('tcpConnectBtn').addEventListener('click', () => {
      if (state.tcpState === 'online' || state.tcpState === 'connecting') {
        sendBridge({ type: 'disconnect' });
        return;
      }
      const host = hostInput.value.trim();
      const port = Number(portInput.value);
      if (!host) {
        setTcpState('error', '请先填写 ESP8266 IP。');
        hostInput.focus();
        return;
      }
      if (!Number.isInteger(port) || port < 1 || port > 65535) {
        setTcpState('error', '端口必须是 1~65535 的整数。');
        portInput.focus();
        return;
      }
      stopDemo(false);
      storageSet('espHost', host);
      storageSet('espPort', String(port));
      sendBridge({ type: 'connect', host, port });
    });

    $('demoBtn').addEventListener('click', () => {
      if (state.demoTimer !== null) stopDemo(true);
      else startDemo();
    });

    $('helloBtn').addEventListener('click', () => {
      sendFrameToDevice(TYPE.HELLO, new TextEncoder().encode('WEB'), 'HELLO 握手');
    });
    $('pingBtn').addEventListener('click', () => {
      sendFrameToDevice(TYPE.PING, new Uint8Array(0), 'PING 心跳');
    });

    const timeZoneSelect = $('timeZoneSelect');
    if (timeZoneSelect) {
      timeZoneSelect.addEventListener('change', updateTimeZoneHint);
      updateTimeZoneHint();
    }
    const timeSyncBtn = $('timeSyncBtn');
    if (timeSyncBtn) {
      timeSyncBtn.addEventListener('click', sendTimeSync);
    }

    $('sendTextBtn').addEventListener('click', sendTcpText);
    $('tcpTextInput').addEventListener('keydown', (e) => {
      if (e.key === 'Enter') sendTcpText();
    });

    $('buildFrameBtn').addEventListener('click', () => {
      try {
        const type = Number($('frameTypeSelect').value);
        const payload = hexToBytes($('payloadHexInput').value);
        if (payload.length > 110) throw new Error('负载超过 110B');
        sendFrameToDevice(type, payload, `自定义 ${payload.length}B 负载`);
      } catch (error) {
        addFrameItem('err', 'HEX', error.message || String(error));
      }
    });

    $('sendRawBtn').addEventListener('click', () => {
      try {
        const raw = hexToBytes($('rawHexInput').value);
        if (!raw.length) throw new Error('HEX 内容为空');
        sendTcpBytes(raw, 'RAW HEX', `${raw.length}B 原始字节`);
      } catch (error) {
        addFrameItem('err', 'HEX', error.message || String(error));
      }
    });

    $('clearFramesBtn').addEventListener('click', () => {
      $('frameList').replaceChildren();
      const empty = document.createElement('div');
      empty.className = 'frame-empty';
      empty.textContent = '帧记录已清空；统计计数继续保留。';
      $('frameList').appendChild(empty);
    });

    ['provSsid', 'provPwd'].forEach((id) => {
      $(id).addEventListener('input', updateProvPreview);
    });
    $('provSendBtn').addEventListener('click', sendWifiProvision);
    $('togglePwdBtn').addEventListener('click', () => {
      const input = $('provPwd');
      const show = input.type === 'password';
      input.type = show ? 'text' : 'password';
      $('togglePwdBtn').textContent = show ? '隐藏' : '显示';
    });

    $('shellSsid').addEventListener('input', updateWifiShellPreview);
    $('shellPwd').addEventListener('input', updateWifiShellPreview);
    $('fillWifiCmdBtn').addEventListener('click', () => {
      fillSerialCommand(updateWifiShellPreview());
    });
    $('fillRtcNowBtn').addEventListener('click', fillRtcNowCommand);

    $('commandSearch').addEventListener('input', (e) => {
      renderCommandLibrary(e.target.value);
    });

    // 串口
    state.serialTransport = storageGet('serialTransport', 'server');
    $('serialTransport').value = state.serialTransport;
    $('baudSelect').value = storageGet('baud', '115200');
    $('serialEnding').value = storageGet('ending', 'cr');

    $('serialTransport').addEventListener('change', (e) => {
      const next = e.target.value;
      state.serialTransportUserChanged = true;
      if (state.serialOpen) {
        if (state.serialTransport === 'server') sendBridge({ type: 'serial_close' });
        else webSerialDisconnect();
      }
      state.serialTransport = next;
      storageSet('serialTransport', next);
      updateSerialTransportUi();
    });

    $('refreshPortsBtn').addEventListener('click', async () => {
      if (state.ws?.readyState === WebSocket.OPEN) {
        sendBridge({ type: 'serial_list' });
      }
      try {
        const resp = await fetch('/api/serial/ports', { cache: 'no-store' });
        const info = await resp.json();
        state.serverSerialAvailable = !!info.available;
        populateServerPorts(info.ports || []);
        updateSerialTransportUi();
      } catch (_) {}
    });

    $('baudSelect').addEventListener('change', (e) => storageSet('baud', e.target.value));
    $('serialEnding').addEventListener('change', (e) => storageSet('ending', e.target.value));
    $('serialPortSelect').addEventListener('change', (e) => storageSet('serialPort', e.target.value));

    $('serialConnectBtn').addEventListener('click', serialToggleConnection);
    $('serialSendBtn').addEventListener('click', () => {
      const input = $('serialInput');
      const command = input.value;
      if (!command) return;
      serialSendCommand(command);
      input.value = '';
      state.term.historyIndex = state.term.history.length;
    });

    $('serialInput').addEventListener('keydown', (e) => {
      const input = e.currentTarget;
      if (e.key === 'Enter') {
        e.preventDefault();
        $('serialSendBtn').click();
      } else if (e.key === 'ArrowUp') {
        e.preventDefault();
        if (!state.term.history.length) return;
        state.term.historyIndex = Math.max(0, state.term.historyIndex - 1);
        input.value = state.term.history[state.term.historyIndex] || '';
      } else if (e.key === 'ArrowDown') {
        e.preventDefault();
        if (state.term.historyIndex >= state.term.history.length) {
          input.value = '';
          return;
        }
        state.term.historyIndex = Math.min(state.term.history.length, state.term.historyIndex + 1);
        input.value = state.term.history[state.term.historyIndex] || '';
      }
    });

    $('ctrlCBtn').addEventListener('click', () => serialSendBytes(new Uint8Array([0x03])));
    $('tabBtn').addEventListener('click', () => {
      const input = $('serialInput');
      const start = input.selectionStart ?? input.value.length;
      const end = input.selectionEnd ?? start;
      input.value = input.value.slice(0, start) + '  ' + input.value.slice(end);
      input.focus();
      input.setSelectionRange(start + 2, start + 2);
    });
    $('serialClearBtn').addEventListener('click', () => {
      $('serialScreen').replaceChildren();
      state.term.line = null;
      state.term.current = '';
      termSystem('终端显示已清空（设备 Shell 未清屏；可发送 clear）。', 'term-muted');
    });
    $('serialScreen').addEventListener('click', () => $('serialInput').focus());

    if ('serial' in navigator) {
      navigator.serial.addEventListener('disconnect', () => {
        if (state.serialTransport === 'webserial' && state.serialOpen) {
          webSerialDisconnect();
        }
      });
    }
  }

  function init() {
    bindEvents();
    renderCommandLibrary();
    renderQuickCommands();
    updateWifiShellPreview();
    updateProvPreview();
    updateSerialTransportUi();
    renderData();
    updateTcpByteStats();
    setTcpState('offline', '填写 IP 后连接；也可先启动演示数据。');
    setSerialState('closed');

    $('frameList').replaceChildren();
    const empty = document.createElement('div');
    empty.className = 'frame-empty';
    empty.textContent = '等待 TCP 数据。AA55 二进制帧与文本/JSON 行会同时显示在这里。';
    $('frameList').appendChild(empty);

    termSystem('串口终端就绪。USB-TTL 接 USART1（PA9/PA10，共地），波特率 115200。');
    termSystem('TCP 数据通道不执行 Shell；命令请在此终端发送，默认以 CR 结尾（LF 也被固件接受）。', 'term-muted');
    requestAnimationFrame(drawWave);

    loadServerInfo();
    connectBridge();
  }

  document.addEventListener('DOMContentLoaded', init);
})();

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
STM32 Health Monitor - Web 调试服务

作用：
  1. 提供网页调试台；
  2. 在网页和 ESP8266 TCP Server 之间做 WebSocket <-> TCP 转发；
  3. 提供最新 debug APK 下载，方便手机直接安装。

仅使用 Python 标准库，不需要 pip install。

运行：
  python server.py
  python server.py --port 8000 --no-browser
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import socket
import struct
import sys
import threading
import time
import webbrowser
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

try:
    import serial  # type: ignore
    from serial.tools import list_ports  # type: ignore

    SERIAL_AVAILABLE = True
except Exception:  # pyserial 是可选依赖；缺失时网页仍可用 Web Serial/TCP 调试。
    serial = None  # type: ignore
    list_ports = None  # type: ignore
    SERIAL_AVAILABLE = False

BASE_DIR = Path(__file__).resolve().parent
PROJECT_DIR = BASE_DIR.parent
WEBAPP_DIR = BASE_DIR / "webapp"
INDEX_FILE = WEBAPP_DIR / "index.html"
VERSION_FILE = BASE_DIR / "version.json"
DEFAULT_APK = (
    PROJECT_DIR
    / "AndroidHealthApp"
    / "app"
    / "build"
    / "outputs"
    / "apk"
    / "debug"
    / "app-debug.apk"
)

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
MAX_WS_PAYLOAD = 1 * 1024 * 1024
DEFAULT_BAUD = 115200


def serial_port_list() -> list[dict]:
    """返回运行 server.py 的电脑上的串口列表。"""
    if not SERIAL_AVAILABLE or list_ports is None:
        return []

    ports: list[dict] = []
    try:
        for item in list_ports.comports():
            description = item.description or ""
            hwid = item.hwid or ""
            ports.append(
                {
                    "device": item.device,
                    "description": description,
                    "hwid": hwid,
                }
            )
    except Exception as exc:  # 某些虚拟串口驱动会在枚举时抛异常。
        print(f"[串口] 枚举失败: {exc}")
        return []

    def port_score(port: dict) -> tuple[int, str]:
        text = f"{port['description']} {port['hwid']}".upper()
        # 优先板载 USB-TTL（CH340/CP210x/FT232 等），蓝牙串口通常不是调试口。
        if any(key in text for key in ("CH340", "CH341", "CP210", "FTDI", "FT232", "USB SERIAL", "JTAG")):
            group = 0
        elif text.startswith("USB") or "USB\\" in text:
            group = 1
        else:
            group = 2
        return group, port["device"]

    return sorted(ports, key=port_score)


def resolve_apk_path(cli_apk: str | None = None) -> Path:
    """优先使用 --apk；否则在构建产物和项目根目录发布包中选最新的一个。"""
    if cli_apk:
        return Path(cli_apk).expanduser().resolve()

    candidates = [DEFAULT_APK]
    candidates.extend(PROJECT_DIR.glob("HealthMonitor-v*.apk"))

    existing = [path for path in candidates if path.is_file()]
    if existing:
        return max(existing, key=lambda path: path.stat().st_mtime).resolve()
    return DEFAULT_APK.resolve()


def human_size(num: int) -> str:
    value = float(num)
    for unit in ("B", "KB", "MB", "GB"):
        if value < 1024.0 or unit == "GB":
            return f"{value:.1f} {unit}" if unit != "B" else f"{int(value)} B"
        value /= 1024.0
    return f"{value:.1f} GB"


def lan_ipv4_list() -> list[str]:
    ips: list[str] = []

    def add(ip: str) -> None:
        if ip and not ip.startswith("127.") and ip not in ips:
            ips.append(ip)

    # 优先得到当前访问外网时使用的网卡 IP；不会真正发送数据包。
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        probe.connect(("8.8.8.8", 80))
        add(probe.getsockname()[0])
    except OSError:
        pass
    finally:
        probe.close()

    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            add(info[4][0])
    except OSError:
        pass

    return ips


def find_available_port(host: str, start_port: int, attempts: int = 30) -> int:
    for port in range(start_port, start_port + attempts):
        test_socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            test_socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            test_socket.bind((host, port))
            return port
        except OSError:
            continue
        finally:
            test_socket.close()
    raise RuntimeError(f"从 {start_port} 开始的 {attempts} 个端口均被占用")


class WebSocketConnection:
    """单个浏览器标签页对应一个实例，并可维护一条到 ESP8266 的 TCP 连接。"""

    def __init__(self, handler: "DebugHandler") -> None:
        self.handler = handler
        self.ws = handler.connection
        self.client = handler.client_address[0]
        self.send_lock = threading.Lock()
        self.state_lock = threading.Lock()
        self.upstream: socket.socket | None = None
        self.session = 0
        self.serial_conn: "serial.Serial | None" = None
        self.serial_session = 0
        self.serial_lock = threading.RLock()
        self.closed = False

    def run(self) -> None:
        self.handler.log_message("WebSocket 已连接: %s", self.client)
        try:
            while True:
                message = self.read_message()
                if message is None:
                    break
                try:
                    request = json.loads(message)
                except (json.JSONDecodeError, TypeError):
                    self.send_event("error", message="网页消息不是合法 JSON")
                    continue
                self.handle_browser_message(request)
        except (ConnectionError, OSError) as exc:
            self.handler.log_message("WebSocket 结束: %s (%s)", self.client, exc)
        finally:
            self.close_upstream(notify=False)
            self.close_serial(notify=False)
            with self.send_lock:
                self.closed = True
            try:
                self.ws.close()
            except OSError:
                pass
            self.handler.log_message("WebSocket 已断开: %s", self.client)

    # ---------- 浏览器消息处理 ----------

    def handle_browser_message(self, request: dict) -> None:
        msg_type = request.get("type")

        if msg_type == "connect":
            host = str(request.get("host", "")).strip()
            try:
                port = int(request.get("port", 8080))
            except (TypeError, ValueError):
                self.send_event("error", message="端口必须是 1-65535 的数字")
                return

            if not host:
                self.send_event("error", message="请填写 ESP8266 的 IP 地址")
                return
            if not 1 <= port <= 65535:
                self.send_event("error", message="端口范围应为 1-65535")
                return

            self.open_upstream(host, port)

        elif msg_type == "send":
            self.send_upstream_data(
                data=request.get("data"),
                data_b64=request.get("data_b64"),
            )

        elif msg_type == "disconnect":
            self.close_upstream(notify=True)

        elif msg_type == "serial_list":
            self.send_serial_ports()

        elif msg_type == "serial_open":
            self.open_serial(
                str(request.get("port", "")).strip(),
                request.get("baud", DEFAULT_BAUD),
            )

        elif msg_type == "serial_data":
            self.send_serial_data(
                data=request.get("data"),
                data_b64=request.get("data_b64"),
            )

        elif msg_type == "serial_close":
            self.close_serial(notify=True)

        else:
            self.send_event("error", message=f"未知消息类型: {msg_type!r}")

    def open_upstream(self, host: str, port: int) -> None:
        self.close_upstream(notify=False)

        with self.state_lock:
            self.session += 1
            session = self.session

        self.send_event(
            "connecting",
            message=f"正在连接 {host}:{port}",
            host=host,
            port=port,
            session=session,
        )
        self.handler.log_message("TCP 连接请求: %s:%s (session %s)", host, port, session)

        try:
            sock = socket.create_connection((host, port), timeout=5.0)
            sock.settimeout(None)
        except socket.timeout:
            self.send_event(
                "error",
                message="连接超时：确认 ESP8266 已连热点、IP 正确且已启动 TCP Server",
                session=session,
            )
            return
        except OSError as exc:
            self.send_event(
                "error",
                message=self.tcp_error_text(exc),
                session=session,
            )
            return

        with self.state_lock:
            if session != self.session:
                sock.close()
                return
            self.upstream = sock

        self.send_event(
            "connected",
            message=f"已连接 {host}:{port}",
            host=host,
            port=port,
            session=session,
        )
        self.handler.log_message("TCP 已连接: %s:%s (session %s)", host, port, session)

        reader = threading.Thread(
            target=self.upstream_reader,
            args=(session, sock),
            daemon=True,
            name=f"tcp-reader-{self.client}",
        )
        reader.start()

    def close_upstream(self, notify: bool) -> None:
        with self.state_lock:
            sock = self.upstream
            self.upstream = None
            self.session += 1
            session = self.session

        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass

        if notify:
            self.send_event(
                "disconnected",
                message="调试网页已主动断开 TCP 连接",
                session=session,
            )

    @staticmethod
    def decode_browser_bytes(data: object, data_b64: object) -> bytes | None:
        if isinstance(data_b64, str) and data_b64:
            try:
                raw = base64.b64decode(data_b64, validate=True)
            except (ValueError, TypeError):
                return None
            return raw if raw else None

        if isinstance(data, str) and data:
            return data.encode("utf-8")
        return None

    def send_upstream_data(self, data: object = None, data_b64: object = None) -> None:
        raw = self.decode_browser_bytes(data, data_b64)
        if raw is None:
            self.send_event("error", message="发送数据为空或 Base64 不合法")
            return

        with self.state_lock:
            sock = self.upstream

        if sock is None:
            self.send_event("error", message="尚未连接 ESP8266，无法发送")
            return

        try:
            sock.sendall(raw)
        except OSError as exc:
            self.send_event("error", message=f"发送失败：{exc}")
            self.close_upstream(notify=False)

    def upstream_reader(self, session: int, sock: socket.socket) -> None:
        try:
            while True:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                encoded = base64.b64encode(chunk).decode("ascii")
                self.send_event("tcp_data", data_b64=encoded, session=session)
        except OSError as exc:
            self.handler.log_message("TCP 读取异常: %s", exc)
        finally:
            current = False
            with self.state_lock:
                if session == self.session and self.upstream is sock:
                    self.upstream = None
                    current = True

            try:
                sock.close()
            except OSError:
                pass

            if current:
                self.send_event(
                    "disconnected",
                    message="ESP8266 已关闭连接或网络中断",
                    session=session,
                )
                self.handler.log_message("TCP 断开 (session %s)", session)

    @staticmethod
    def tcp_error_text(exc: OSError) -> str:
        if isinstance(exc, socket.gaierror):
            return "IP 地址或主机名无效"
        if isinstance(exc, ConnectionRefusedError):
            return "连接被拒绝：确认 ESP8266 已连入同一热点，且固件已自动建立 8080 TCP Server"
        if isinstance(exc, socket.timeout):
            return "连接超时：检查 IP、热点和防火墙"
        if isinstance(exc, OSError):
            return f"无法连接：{exc}"
        return "连接失败"

    # ---------- 服务端串口 ----------

    def send_serial_ports(self) -> None:
        self.send_event(
            "serial_ports",
            available=SERIAL_AVAILABLE,
            ports=serial_port_list(),
        )

    def open_serial(self, port: str, baud: object) -> None:
        if not SERIAL_AVAILABLE:
            self.send_event(
                "serial_state",
                state="error",
                message="当前 Python 未安装 pyserial。请在服务器电脑执行 pip install pyserial，或改用网页的 Web Serial 直连。",
            )
            return

        if not port:
            self.send_event("serial_state", state="error", message="请选择串口号")
            return

        try:
            baudrate = int(baud)
        except (TypeError, ValueError):
            self.send_event("serial_state", state="error", message="波特率必须是整数")
            return

        if not 1 <= baudrate <= 4_000_000:
            self.send_event("serial_state", state="error", message="波特率超出合理范围")
            return

        self.close_serial(notify=False)

        with self.serial_lock:
            self.serial_session += 1
            session = self.serial_session

        self.send_event(
            "serial_state",
            state="opening",
            port=port,
            baud=baudrate,
            session=session,
            message=f"正在打开 {port} @ {baudrate}",
        )

        try:
            ser = serial.Serial(
                port=port,
                baudrate=baudrate,
                bytesize=serial.EIGHTBITS,
                parity=serial.PARITY_NONE,
                stopbits=serial.STOPBITS_ONE,
                timeout=0.2,
                write_timeout=2.0,
            )
        except Exception as exc:
            self.send_event(
                "serial_state",
                state="error",
                port=port,
                session=session,
                message=f"打开串口失败：{exc}",
            )
            self.handler.log_message("串口打开失败 %s: %s", port, exc)
            return

        with self.serial_lock:
            if session != self.serial_session:
                try:
                    ser.close()
                except Exception:
                    pass
                return
            self.serial_conn = ser

        self.handler.log_message("串口已打开: %s @ %s", port, baudrate)
        self.send_event(
            "serial_state",
            state="open",
            port=port,
            baud=baudrate,
            session=session,
            message=f"{port} 已连接（{baudrate} 8N1）",
        )

        reader = threading.Thread(
            target=self.serial_reader,
            args=(session, ser),
            daemon=True,
            name=f"serial-reader-{self.client}",
        )
        reader.start()

    def close_serial(self, notify: bool, reason: str = "串口已关闭") -> None:
        with self.serial_lock:
            ser = self.serial_conn
            self.serial_conn = None
            self.serial_session += 1
            session = self.serial_session

        if ser is not None:
            try:
                ser.close()
            except Exception:
                pass

        if notify:
            self.send_event(
                "serial_state",
                state="closed",
                session=session,
                message=reason,
            )

    def send_serial_data(self, data: object = None, data_b64: object = None) -> None:
        raw = self.decode_browser_bytes(data, data_b64)
        if raw is None:
            self.send_event("serial_state", state="error", message="串口发送内容为空或编码错误")
            return

        with self.serial_lock:
            ser = self.serial_conn
            if ser is None:
                self.send_event("serial_state", state="error", message="串口尚未连接")
                return
            try:
                ser.write(raw)
                ser.flush()
            except Exception as exc:
                self.send_event("serial_state", state="error", message=f"串口写入失败：{exc}")
                self.serial_conn = None
                try:
                    ser.close()
                except Exception:
                    pass
                return

    def serial_reader(self, session: int, ser: "serial.Serial") -> None:
        try:
            while True:
                try:
                    chunk = ser.read(4096)
                except Exception as exc:
                    self.handler.log_message("串口读取异常: %s", exc)
                    break

                if not chunk:
                    continue

                encoded = base64.b64encode(chunk).decode("ascii")
                self.send_event("serial_data", data_b64=encoded, session=session)
        finally:
            current = False
            with self.serial_lock:
                if session == self.serial_session and self.serial_conn is ser:
                    self.serial_conn = None
                    current = True

            try:
                ser.close()
            except Exception:
                pass

            if current:
                self.send_event(
                    "serial_state",
                    state="closed",
                    session=session,
                    message="串口设备已断开或读取结束",
                )

    # ---------- WebSocket 帧 ----------

    def read_exact(self, length: int) -> bytes:
        chunks = bytearray()
        while len(chunks) < length:
            chunk = self.ws.recv(length - len(chunks))
            if not chunk:
                raise ConnectionError("WebSocket 已关闭")
            chunks.extend(chunk)
        return bytes(chunks)

    def read_message(self) -> str | None:
        fragments = bytearray()
        message_opcode: int | None = None

        while True:
            first, second = self.read_exact(2)
            fin = bool(first & 0x80)
            opcode = first & 0x0F
            masked = bool(second & 0x80)
            length = second & 0x7F

            if length == 126:
                length = struct.unpack("!H", self.read_exact(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self.read_exact(8))[0]

            if length > MAX_WS_PAYLOAD:
                self.close_websocket(1009, b"payload too large")
                return None

            mask = self.read_exact(4) if masked else b""
            payload = self.read_exact(length) if length else b""

            if masked:
                payload = bytes(byte ^ mask[index % 4] for index, byte in enumerate(payload))

            if opcode == 0x8:  # close
                self.close_websocket(1000, payload[:2] if len(payload) >= 2 else b"")
                return None

            if opcode == 0x9:  # ping
                self.send_frame(payload, opcode=0xA)
                continue

            if opcode == 0xA:  # pong
                continue

            if opcode == 0x1:  # text
                message_opcode = opcode
                fragments.extend(payload)
            elif opcode == 0x0 and message_opcode is not None:
                fragments.extend(payload)
            else:
                # 调试页只发送文本；其他类型直接忽略。
                continue

            if fin:
                try:
                    return fragments.decode("utf-8")
                except UnicodeDecodeError:
                    self.send_event("error", message="网页发送了非 UTF-8 消息")
                    return None

    def send_event(self, event_type: str, **fields) -> None:
        payload = {"type": event_type, "time": time.time(), **fields}
        text = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
        self.send_frame(text.encode("utf-8"), opcode=0x1)

    def send_frame(self, payload: bytes, opcode: int = 0x1) -> None:
        if not isinstance(payload, bytes):
            payload = bytes(payload)

        header = bytearray([0x80 | opcode])
        length = len(payload)

        if length < 126:
            header.append(length)
        elif length <= 0xFFFF:
            header.append(126)
            header.extend(struct.pack("!H", length))
        else:
            header.append(127)
            header.extend(struct.pack("!Q", length))

        with self.send_lock:
            if self.closed:
                return
            try:
                self.ws.sendall(bytes(header) + payload)
            except OSError:
                self.closed = True

    def close_websocket(self, code: int = 1000, body: bytes = b"") -> None:
        payload = struct.pack("!H", code) + body
        self.send_frame(payload, opcode=0x8)
        with self.send_lock:
            self.closed = True


class DebugHandler(BaseHTTPRequestHandler):
    server_version = "STM32HealthDebug/1.0"

    # 由 main() 注入
    apk_path: Path = DEFAULT_APK
    start_port: int = 8000

    def log_message(self, fmt: str, *args) -> None:
        timestamp = datetime.now().strftime("%H:%M:%S")
        sys.stdout.write(f"[{timestamp}] {self.client_address[0]} - {fmt % args}\n")
        sys.stdout.flush()

    def do_HEAD(self) -> None:
        self.handle_get(send_body=False)

    def do_GET(self) -> None:
        self.handle_get(send_body=True)

    def handle_get(self, send_body: bool) -> None:
        parsed = urlparse(self.path)
        path = parsed.path

        if path == "/ws":
            if send_body:
                self.handle_websocket_upgrade()
            return

        if path in ("/", "/index.html"):
            self.serve_file(INDEX_FILE, "text/html; charset=utf-8", no_cache=True, send_body=send_body)
            return

        if path in ("/app.js", "/styles.css"):
            content_type = (
                "text/javascript; charset=utf-8"
                if path.endswith(".js")
                else "text/css; charset=utf-8"
            )
            self.serve_file(WEBAPP_DIR / path.lstrip("/"), content_type, no_cache=True, send_body=send_body)
            return

        if path in ("/app-debug.apk", "/app.apk"):
            self.serve_apk(send_body=send_body)
            return

        if path == "/api/info":
            self.serve_json(self.build_info(), send_body=send_body)
            return

        if path == "/api/serial/ports":
            self.serve_json(
                {
                    "available": SERIAL_AVAILABLE,
                    "ports": serial_port_list(),
                    "defaultBaud": DEFAULT_BAUD,
                },
                send_body=send_body,
            )
            return

        if path == "/update.json":
            self.serve_json(self.build_update_info(), send_body=send_body)
            return

        if path == "/favicon.ico":
            self.send_response(204)
            self.end_headers()
            return

        self.serve_text(404, "Not Found", "未找到该地址。请打开 / 进入调试台，或下载 /app-debug.apk。", send_body)

    def build_info(self) -> dict:
        apk = self.apk_path
        apk_info = {
            "available": apk.is_file(),
            "name": apk.name,
            "path": str(apk),
            "url": "/app-debug.apk",
        }
        if apk.is_file():
            stat = apk.stat()
            apk_info.update(
                size=stat.st_size,
                sizeText=human_size(stat.st_size),
                modified=datetime.fromtimestamp(stat.st_mtime).isoformat(timespec="seconds"),
            )

        version_file = self.read_version_file()

        return {
            "service": "stm32-health-web-debug",
            "version": "2.0.0",
            "firmwareProtocol": "AA55-v1-binary",
            "defaultEspPort": 8080,
            "defaultBaud": DEFAULT_BAUD,
            "lanIps": lan_ipv4_list(),
            "apk": apk_info,
            "apkVersion": {
                "versionCode": version_file.get("versionCode"),
                "versionName": version_file.get("versionName"),
            },
            "serial": {
                "available": SERIAL_AVAILABLE,
                "ports": serial_port_list(),
            },
            "protocol": {
                "sof": ["AA", "55"],
                "version": 1,
                "crc": "CRC16/MODBUS over VER..PAYLOAD",
                "maxPayload": 110,
                "types": {
                    "0x01": "HELLO",
                    "0x02": "PING",
                    "0x03": "PONG",
                    "0x10": "ENV_DATA",
                    "0x11": "VITALS_DATA",
                    "0x12": "WAVE_DATA",
                    "0x13": "PARAMS",
                    "0x20": "COMMAND",
                    "0x21": "WIFI_PROV",
                    "0x22": "WIFI_STATUS",
                    "0x7F": "ACK",
                },
            },
            "updateUrl": "/update.json",
            "time": datetime.now().isoformat(timespec="seconds"),
        }

    @staticmethod
    def read_version_file() -> dict:
        try:
            data = json.loads(VERSION_FILE.read_text(encoding="utf-8"))
            return data if isinstance(data, dict) else {}
        except (OSError, json.JSONDecodeError):
            return {}

    @staticmethod
    def sha256_of_apk(apk: Path) -> str:
        digest = hashlib.sha256()
        try:
            with apk.open("rb") as file_obj:
                for chunk in iter(lambda: file_obj.read(64 * 1024), b""):
                    digest.update(chunk)
        except OSError:
            return ""
        return digest.hexdigest()

    def build_update_info(self) -> dict:
        apk = self.apk_path
        version_file = self.read_version_file()

        try:
            version_code = int(version_file.get("versionCode", 1))
        except (TypeError, ValueError):
            version_code = 1

        version_name = str(version_file.get("versionName", "1.0"))
        notes = str(
            version_file.get(
                "notes",
                "新版本包含网页调试、TCP 数据显示和稳定性改进。",
            )
        )

        info: dict = {
            "versionCode": version_code,
            "versionName": version_name,
            "apkUrl": "/app-debug.apk",
            "notes": notes,
            "publishedAt": version_file.get("builtAt")
            or datetime.now().isoformat(timespec="seconds"),
            "available": apk.is_file(),
        }

        if apk.is_file():
            stat = apk.stat()
            info["apkSize"] = stat.st_size
            info["apkSizeText"] = human_size(stat.st_size)
            info["sha256"] = (
                version_file.get("sha256")
                if isinstance(version_file.get("sha256"), str)
                and version_file.get("sha256")
                else self.sha256_of_apk(apk)
            )
        else:
            info["available"] = False
            info["message"] = "服务器尚未找到 APK 文件。"

        return info

    def serve_json(self, data: dict, send_body: bool = True, status: int = 200) -> None:
        body = json.dumps(data, ensure_ascii=False, indent=2).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        if send_body:
            self.wfile.write(body)

    def serve_text(
        self, status: int, reason: str, text: str, send_body: bool = True
    ) -> None:
        body = text.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if send_body:
            self.wfile.write(body)

    def serve_file(
        self,
        file_path: Path,
        content_type: str,
        no_cache: bool = False,
        send_body: bool = True,
    ) -> None:
        if not file_path.is_file():
            self.serve_text(404, "Not Found", f"文件不存在：{file_path}", send_body)
            return

        try:
            body = file_path.read_bytes()
        except OSError as exc:
            self.serve_text(500, "Internal Server Error", f"读取文件失败：{exc}", send_body)
            return

        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        if no_cache:
            self.send_header("Cache-Control", "no-store, must-revalidate")
        self.end_headers()
        if send_body:
            self.wfile.write(body)

    def serve_apk(self, send_body: bool = True) -> None:
        apk = self.apk_path
        if not apk.is_file():
            message = (
                "APK 文件不存在。\n\n"
                f"预期路径：{apk}\n"
                "请先运行 AndroidHealthApp 里的构建脚本生成 app-debug.apk，"
                "或使用 --apk 参数指定 APK。"
            )
            self.serve_text(404, "Not Found", message, send_body)
            return

        try:
            file_size = apk.stat().st_size
        except OSError as exc:
            self.serve_text(500, "Internal Server Error", f"读取 APK 失败：{exc}", send_body)
            return

        self.send_response(200)
        self.send_header("Content-Type", "application/vnd.android.package-archive")
        self.send_header("Content-Length", str(file_size))
        self.send_header(
            "Content-Disposition",
            'attachment; filename="stm32-health-debug.apk"',
        )
        self.send_header("Cache-Control", "no-cache")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()

        if not send_body:
            return

        try:
            with apk.open("rb") as file_obj:
                while True:
                    chunk = file_obj.read(64 * 1024)
                    if not chunk:
                        break
                    self.wfile.write(chunk)
        except (BrokenPipeError, ConnectionResetError):
            self.log_message("APK 下载被客户端中断: %s", self.client_address[0])

    def is_same_origin_allowed(self) -> bool:
        origin = self.headers.get("Origin")
        if not origin:
            return True  # curl、脚本或非浏览器客户端

        parsed_origin = urlparse(origin)
        origin_host = (parsed_origin.hostname or "").lower()
        host_header = (self.headers.get("Host") or "").lower()

        if origin_host in ("localhost", "127.0.0.1"):
            return True
        if parsed_origin.netloc.lower() == host_header:
            return True

        # 允许通过本机任一局域网 IP 打开页面后，Origin 与 Host 仅在大小写等方面不同。
        try:
            host_name = (urlparse(f"http://{host_header}").hostname or "").lower()
        except ValueError:
            host_name = ""
        if host_name and origin_host == host_name:
            return True

        self.log_message("拒绝跨源 WebSocket: Origin=%s Host=%s", origin, host_header)
        return False

    def handle_websocket_upgrade(self) -> None:
        if not self.is_same_origin_allowed():
            self.serve_text(403, "Forbidden", "不允许的 WebSocket Origin。")
            return

        upgrade = self.headers.get("Upgrade", "")
        connection = self.headers.get("Connection", "")
        websocket_key = self.headers.get("Sec-WebSocket-Key", "")

        if "websocket" not in upgrade.lower() or "upgrade" not in connection.lower():
            self.serve_text(400, "Bad Request", "需要 WebSocket Upgrade 请求。")
            return

        if not websocket_key:
            self.serve_text(400, "Bad Request", "缺少 Sec-WebSocket-Key。")
            return

        accept_bytes = hashlib.sha1((websocket_key + WS_GUID).encode("ascii")).digest()
        accept = base64.b64encode(accept_bytes).decode("ascii")

        response = (
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Accept: {accept}\r\n"
            "\r\n"
        )
        self.connection.sendall(response.encode("ascii"))

        connection = WebSocketConnection(self)
        connection.run()


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="STM32 Health 网页调试服务")
    parser.add_argument("--host", default="0.0.0.0", help="监听地址，默认 0.0.0.0")
    parser.add_argument("--port", type=int, default=8000, help="起始端口，默认 8000；占用时自动后移")
    parser.add_argument("--apk", default=None, help="APK 文件路径；默认自动选择最新 APK")
    parser.add_argument("--no-browser", action="store_true", help="启动后不自动打开浏览器")
    return parser.parse_args()


def main() -> int:
    args = parse_args()

    if not INDEX_FILE.is_file():
        print(f"[错误] 找不到网页文件：{INDEX_FILE}")
        return 1

    DebugHandler.apk_path = resolve_apk_path(args.apk)

    try:
        port = find_available_port(args.host, args.port)
    except RuntimeError as exc:
        print(f"[错误] {exc}")
        return 1

    if port != args.port:
        print("!" * 68)
        print(f"[警告] 首选端口 {args.port} 已被占用，本次服务改到 {port}。")
        print(f"       如果你在浏览器打开 http://localhost:{args.port}/ 看到无样式旧页面，")
        print("       请关闭占用该端口的旧版 server.py / 调试.bat 窗口，再重新启动。")
        print("!" * 68)

    try:
        httpd = ThreadingHTTPServer((args.host, port), DebugHandler)
    except OSError as exc:
        print(f"[错误] 无法在 {args.host}:{port} 启动服务：{exc}")
        return 1

    httpd.daemon_threads = True
    local_url = f"http://localhost:{port}/"
    lan_ips = lan_ipv4_list()

    print("=" * 68)
    print(" STM32 Health 网页调试服务已启动")
    print("=" * 68)
    print(f"  本机浏览器 : {local_url}")
    if lan_ips:
        for ip in lan_ips:
            print(f"  手机/局域网: http://{ip}:{port}/")
    else:
        print("  手机/局域网: 未检测到局域网 IPv4 地址")
    print()
    print(f"  APK 文件   : {DebugHandler.apk_path}")
    if DebugHandler.apk_path.is_file():
        print(f"  APK 大小   : {human_size(DebugHandler.apk_path.stat().st_size)}")
    else:
        print("  APK 状态   : 文件不存在（网页仍可调试，下载链接会提示）")
    print()

    ports = serial_port_list()
    if SERIAL_AVAILABLE:
        if ports:
            print("  服务端串口 : " + ", ".join(p["device"] for p in ports))
        else:
            print("  服务端串口 : pyserial 已就绪，当前未枚举到串口设备")
    else:
        print("  服务端串口 : 未启用（可选 pip install pyserial；也可使用网页 Web Serial）")

    print()
    print("  使用前提   : 电脑、手机、ESP8266 位于同一个手机热点/局域网；")
    print("               Shell 命令请在网页“串口终端”或本机串口中输入；")
    print("               ESP8266 联网后会自动建立 8080 TCP Server。")
    print("  停止服务   : 在本窗口按 Ctrl+C。")
    print("=" * 68)

    if not args.no_browser:
        threading.Timer(0.7, lambda: webbrowser.open(local_url)).start()

    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\n正在停止服务...")
    finally:
        httpd.server_close()

    return 0


if __name__ == "__main__":
    sys.exit(main())

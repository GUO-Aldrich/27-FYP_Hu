# STM32 + ESP8266 便携式健康监测终端

基于 **STM32F103xB、ESP8266、MAX30102、AHT20、NTC 与 ST7789V 横屏** 的便携健康监测系统。设备端完成心率 / 血氧 / PPG 波形 / 环境温湿度 / 体表温度采集与本地 HUD 显示，通过 Wi-Fi/TCP 向 Android App 和 Web 调试台发送二进制协议帧，同时兼容旧版 JSON 文本行。

当前 Android 版本：**v1.5（versionCode 7）**；通信协议版本：`0x01`；ESP8266 TCP Server 端口：**8080**。

> 项目中的心率、血氧和体温数据来自入门级传感器与经验算法，仅用于嵌入式系统、物联网与交互设计学习，**不能替代医疗器械测量与诊断**。

---

## 目录

- [功能总览](#功能总览)
- [系统架构](#系统架构)
- [硬件连接](#硬件连接)
- [目录结构](#目录结构)
- [快速开始](#快速开始)
- [Wi-Fi 配网与连接](#wi-fi-配网与连接)
- [通信协议说明](#通信协议说明)
- [串口 Shell](#串口-shell)
- [实现备注与已知限制](#实现备注与已知限制)
- [常见问题](#常见问题)

---

## 功能总览

### 1. STM32 固件

- **MAX30102**：50 Hz 采样，200 点 / 约 4 s 窗口计算心率与血氧；PPG IR 波形分批上报。
- **AHT20**：采集环境温度与相对湿度。
- **NTC 探头 + 电池分压 ADC**：采集体表温度、电池电压 / 电量；具备接触等待、稳定判定和开路 / 短路检查。
- **ST7789V 240×320 LCD**：旋转为 320×240 横屏，包含四页 HUD：
  1. `HEALTH / DASH`：心率、血氧、体温、PPG 波形、室内温湿度和状态芯片；
  2. `CLOCK`：大字时间、日期 / 周数、天气与室内环境；
  3. `WIFI / LINK`：SSID、信道、RSSI、IP、TCP 链路与网络状态；
  4. `SYS / INFO`：芯片、固件运行时间、引脚 / IO 映射等系统信息。
- 开机动画、按键页面切换与横向 / 纵向扫描过渡；无全屏帧缓冲，使用行缓冲和局部裁剪绘制。
- **RTC 与时间同步**：支持 SNTP 首次联网后按 UTC+8 写入 RTC，也支持 App / Web 通过 `0x20 SET_TIME` 手动同步时区时间。
- **ESP8266 配网与外网功能**：
  - Station 模式连接手机热点或路由器；
  - 联网失败后可进入固定 SoftAP 配网模式；
  - 凭据同时保存在 ESP-AT Flash 与 STM32 末页 Flash；
  - 直接通过 HTTP 访问 ip-api.com 做城市级 IP 定位，再访问 Open-Meteo 获取天气；
  - TCP Server 支持多连接，App、Web 调试台和天气 HTTP 客户端链路相互隔离。
- **可靠性设计**：双串口环形缓冲满保护与溢出计数、UART ORE/FE/NE 错误恢复、AT 完整行匹配、天气事务阶段状态机、发送失败退避、配网状态超时与 IP 补发。
- **资源优化**：`-Os` 优化、缩小算法窗口与显示行缓冲、定点格式化以避免引入浮点 `printf`。链接脚本给程序分配 127 KB Flash，保留末 1 KB 作为 Wi-Fi 凭据区。

### 2. Android App（Kotlin）

- 底部 Dock：**监测、连接、参数、关于**。
- 实时显示心率、血氧、体温、环境温湿度、PPG 波形和数据新鲜度。
- 支持：
  - 手动输入 ESP8266 IP 和端口；
  - 扫描手机热点 / 局域网 `/24` 网段并通过协议握手识别设备；
  - SoftAP 配网表单、ACK 与异步配网状态展示；
  - 时区选择与设备时间同步；
  - 二进制帧 / JSON 解析、帧统计和网络调试页；
  - 从 DebugWeb 服务检查并下载新版 APK（需自行构建或提供 APK）。
- 一条 TCP 连接由 `ConnectionCenter` 与 `TcpHealthClient` 统一管理，发送使用独立写队列，避免在主线程直接进行 Socket 写操作。

### 3. DebugWeb 调试台

[DebugWeb](DebugWeb) 是基于 Python 标准库的网页调试服务，主要能力：

- 网页 ↔ WebSocket ↔ ESP8266 TCP 双向桥接；
- 实时解析 `HELLO / PING / PONG / ENV / VITALS / WAVE / WIFI_STATUS / ACK` 等帧；
- PPG 波形、体征卡片、帧监视器、HELLO/PING/自定义二进制帧；
- `0x21` Wi-Fi 配网表单和 `0x20` 时间同步；
- 浏览器 Web Serial 或服务端 `pyserial` 串口 Shell；
- 固件常用命令库、APK 下载与 `version.json` 版本检查接口。

---

## 系统架构

```mermaid
flowchart LR
    SEN[传感器组<br/>MAX30102 / AHT20 / NTC / 电池ADC] --> MCU[STM32F103xB<br/>采样 · 算法 · UI · 协议组帧]
    KEY[按键 / RTC / LED / 蜂鸣器] --> MCU
    MCU <-->|USART2 115200 / AT| ESP[ESP8266<br/>Wi-Fi · TCP Server :8080 · HTTP/SNTP]
    MCU <-->|USART1 115200 / Shell| PC[电脑串口终端 / DebugWeb Serial]

    ESP <-->|同一局域网或手机热点| APP[Android App]
    ESP <-->|TCP 桥接| WEB[DebugWeb Python 服务 :8000]
    WEB --> BROWSER[浏览器调试控制台]

    ESP -->|HTTP 明文请求| GEO[ip-api.com 定位]
    ESP -->|HTTP 明文请求| WX[Open-Meteo 天气]
```

设备主动每约 **2 s** 合并发送一次 `ENV(0x10) + VITALS(0x11)` 以及兼容 JSON 行；PPG 波形每 **25 个样本**或最长约 **500 ms** 打包为 `WAVE(0x12)`。TCP 客户端接入后，设备会立即发送一帧 `HELLO`（负载为 `STM32_HEALTH`），并对收到的 `HELLO / PING / COMMAND` 做出应答。

---

## 硬件连接

引脚定义来自 [main.h](STM32_Health/Core/Inc/main.h)、[i2c.c](STM32_Health/Core/Src/i2c.c)、[spi.c](STM32_Health/Core/Src/spi.c) 和 [usart.c](STM32_Health/Core/Src/usart.c)。

| 模块 / 信号 | STM32 引脚 | 外设 / 说明 |
|---|---|---|
| MAX30102 SCL / SDA | PB6 / PB7 | I2C1，100 kHz |
| AHT20 SCL / SDA | PB10 / PB11 | I2C2，100 kHz |
| ST7789V SCK / MOSI | PA5 / PA7 | SPI1，TX DMA |
| ST7789V DC / RST | PA1 / PA8 | 命令 / 数据选择与硬件复位 |
| ESP8266 TX/RX | PA2 / PA3 | USART2：PA2→ESP RXD，PA3←ESP TXD，115200 8N1 |
| 调试串口 TX/RX | PA9 / PA10 | USART1，115200 8N1，Shell 与日志 |
| NTC 分压中点 | PA6 | ADC1_IN6 |
| 电池电压分压 | PA4 | ADC1_IN4 |
| 按键 A / B / C | PB3 / PB0 / PB1 | 低电平有效的板载按键逻辑 |
| 红 / 黄 LED | PB8 / PB9 | 状态指示 |
| 蜂鸣器 | PA12 | 报警 / 提示音 |
| 运行指示灯 | PC13 | 心跳 / 运行状态 |

接线与使用注意：

- ESP8266 发射电流较大，应使用能够提供足够峰值电流的 **3.3 V** 电源，并与 STM32 共地。
- 串口交叉连接：STM32 `TX` 接模块 `RXD`，STM32 `RX` 接模块 `TXD`。
- ST7789V 的 CS 若硬件需要控制，请按实际模组补充驱动；当前固件主要控制 `DC` 与 `RST`，部分模组可将 CS 直接拉低。
- NTC 体温属于表皮 / 探头温度，需要接触和热稳定时间，不应与医用体温计等同。

---

## 目录结构

```text
27-FYP_Hu/
├── STM32_Health/          # STM32CubeMX HAL 工程、Makefile、EIDE 配置与业务源码
│   ├── Core/              # CubeMX 生成的外设初始化、中断和 main.c
│   ├── Drivers/           # STM32F1xx HAL / CMSIS
│   └── Soucre/            # 业务模块（目录名沿用 Soucre 拼写）
│       ├── AHT20/         # AHT20 温湿度驱动与 shell 命令
│       ├── Alarm/         # NTC、电池 ADC、LED、蜂鸣器和报警逻辑
│       ├── App/           # UI 管理、仪表盘、采样调度、网络应用层
│       ├── ESP8266_WIFI/  # ESP-AT、TCP Server、配网、天气、二进制协议
│       ├── KEY/           # 按键与测试命令
│       ├── LCD/           # ST7789V 驱动和点阵字库
│       ├── MAX30102/      # 心率血氧驱动、算法和调试命令
│       ├── RTC/           # RTC 裸寄存器驱动、UI 与 shell
│       ├── Serial/        # 双串口环形缓冲
│       ├── Shell/         # Letter Shell 及扩展命令
│       └── fixed_util.h   # 定点数格式化 / 解析工具
├── AndroidHealthApp/      # Kotlin Android 工程
│   ├── app/src/main/java/com/stm32/health/
│   ├── app/src/main/res/
│   └── build-debug.ps1    # 无 Android Studio 时的手动构建脚本示例
├── DebugWeb/              # Python 网页调试台
│   ├── server.py          # HTTP + WebSocket + TCP/串口桥接
│   ├── webapp/            # 原生 HTML/CSS/JS 前端
│   ├── version.json       # App 检查更新使用的版本清单
│   └── 启动网页调试.bat
└── README.md
```

> `Soucre` 是当前工程实际使用的目录名，[Makefile](STM32_Health/Makefile) 通过 `Soucre/*/*.c` 自动收集源码。若要重命名为 `Source`，需同步修改 Makefile、EIDE 配置及相关 include 路径。

---

## 快速开始

### 1. 编译并烧录 STM32 固件

环境要求：

- `arm-none-eabi-gcc`、GNU Make（或使用 EIDE / STM32CubeIDE 等兼容工具链）；
- ST-LINK、串口 ISP 或你常用的烧录工具；
- 一片 STM32F103xB（20 KB RAM、128 KB Flash 级别）和已烧录 AT 固件的 ESP8266。

使用 Make：

```bash
cd STM32_Health
make -j4
```

构建产物位于：

```text
STM32_Health/build/STM32_Health.elf
STM32_Health/build/STM32_Health.hex
STM32_Health/build/STM32_Health.bin
```

也可以用 VS Code + EIDE 打开 [STM32_Health.code-workspace](STM32_Health/STM32_Health.code-workspace)。工程当前使用 `-Os` 优化，并在 [STM32F103xx_FLASH.ld](STM32_Health/STM32F103xx_FLASH.ld) 中将 Flash 长度配置为 `127K`；最后 1 KB（起始地址 `0x0801FC00`）用于保存 `HMW1` Wi-Fi 凭据记录。若执行全片擦除，该记录会被清除，需要重新配网或通过 Shell 连接一次。

### 2. 运行 Android App

推荐使用 Android Studio 打开 [AndroidHealthApp](AndroidHealthApp)：

- `minSdk = 23`（Android 6.0）；
- `targetSdk / compileSdk = 35`；
- Kotlin 1.9.24、Android Gradle Plugin 8.5.2、Gradle 8.7。

也可参考 [build-debug.ps1](AndroidHealthApp/build-debug.ps1) 的手动资源编译、Kotlin 编译、DEX、签名和 `version.json` 生成流程。脚本中的 `ToolRoot` 默认值是某台构建机上的本地路径，换电脑运行时应通过 `-ToolRoot` 指向本机包含 build-tools、android-35、JDK17 和 Kotlin/Gradle 依赖的工具目录。

本仓库按“仅源码”方式维护，**未提交根目录的历史 APK**。App 可由 Android Studio 或构建脚本生成：

```text
AndroidHealthApp/app/build/outputs/apk/debug/app-debug.apk
```

### 3. 启动 Web 调试台

需要 Python 3.10+（服务主要使用标准库；`pyserial` 为可选串口依赖）。

```bash
cd DebugWeb
python server.py
```

Windows 下也可双击 [启动网页调试.bat](DebugWeb/启动网页调试.bat)。默认打开：

```text
http://localhost:8000/
```

- 网页中的 **TCP 连接**用于连接 ESP8266 的 `8080` 端口，承载健康数据、配网和校时协议，**不是 Shell 通道**。
- 串口 Shell 可通过网页 Web Serial（仅 `localhost` 或 HTTPS 等安全上下文）或服务端 `pyserial` 打开 USART1。
- 若 8000 端口被旧版 `server.py` 占用，服务可能自动后移端口；以终端实际输出的 URL 为准，并使用 `Ctrl + F5` 强制刷新静态资源。

---

## Wi-Fi 配网与连接

### 方式 A：Android App 配网

1. 让设备进入配网模式。常规联网失败若干轮后固件会自动开启 AP，也可在串口执行：

   ```text
   esp8266 provision
   ```

2. 在手机系统 Wi-Fi 设置中连接设备热点：

   | 项目 | 默认值 |
   |---|---|
   | SSID | `HM-SETUP` |
   | 密码 | `12345678` |
   | 信道 | `6` |
   | 设备网关 | `192.168.4.1` |
   | TCP 端口 | `8080` |

3. 回到 App“连接”页，使用默认网关 `192.168.4.1:8080` 建立 TCP 连接。
4. 在配网表单中填写目标 Wi-Fi 名称和密码并发送 `0x21` 帧。设备先回 ACK，再通过 `0x22 WIFI_STATUS` 异步上报连接中、成功、失败及 IP 地址。
5. 配网成功后，AP 会保留约 30 秒用于状态回传，随后切换到 Station 模式并重建 TCP Server。此时让手机切回同一个路由器 / 手机热点，再使用自动发现或设备 IP 连接。

注意：

- ESP8266 仅支持 **2.4 GHz** Wi-Fi；手机热点需开启 2.4 GHz 兼容模式。
- 多数 Android 手机连接设备 AP 时不能同时开启自身热点。典型流程是先让手机连接 `HM-SETUP` 发送家庭 / 其他热点凭据，再切换到运行 App 的手机热点。
- 部分手机在移动数据在线时可能通过移动网络路由局域网数据。若无法连接 `192.168.4.1`，可临时关闭移动数据，并确认系统没有提示“该 WLAN 无法上网”后仍保持连接。
- App 当前没有实现 `WifiNetworkSpecifier` / `Network.bindSocket` 的应用内 Wi-Fi 绑定，因此需要先到系统设置中连接 AP。

### 方式 B：串口 Shell 直接连接

连接 USART1（PA9/PA10，115200）后执行：

```text
esp8266 test
esp8266 connect "YOUR_SSID" "YOUR_PASSWORD"
esp8266 info
```

ESP-AT 会把凭据保存在自身 Flash；STM32 也会把凭据写入 `0x0801FC00` 的 `HMW1` 记录。下次上电时固件会主动使用缓存凭据连接。

### 自动发现原理

普通 Android 应用无法通过公开系统 API 读取手机热点的已连接设备列表，因此本项目不依赖系统热点设备列表。App 的自动发现会：

1. 枚举手机当前 IPv4 地址和热点 / 局域网网段；
2. 并发尝试连接若干 `/24` 网段的 `8080` 端口；
3. 通过合法 `AA 55` 协议帧、`HELLO` 应答或健康 JSON 行确认设备身份；
4. 找到后取消其余探测 Socket 并建立正式连接。

如果路由器开启了 AP 隔离、客户端隔离或手机热点限制设备互访，自动发现和直连可能失败；此时可在串口执行 `esp8266 info` / `esp8266 getip` 查看 IP，并确认网络允许客户端互访。

---

## 通信协议说明

协议源头文件：[health_proto.h](STM32_Health/Soucre/ESP8266_WIFI/health_proto.h)、[HealthData.kt](AndroidHealthApp/app/src/main/java/com/stm32/health/HealthData.kt)、[server.py](DebugWeb/server.py)。

### 帧格式

所有多字节整数均使用 **小端序**。

```text
+--------+-----+------+------+----------+-----------------+------------+
| AA 55  | VER | TYPE | SEQ  | LEN (2B) | PAYLOAD[LEN]    | CRC16 (2B) |
+--------+-----+------+------+----------+-----------------+------------+
```

- `VER = 0x01`；
- `LEN` 仅表示 `PAYLOAD` 字节数；
- CRC 使用 **CRC16/MODBUS**：多项式反射值 `0xA001`，初值 `0xFFFF`；
- CRC 计算范围为 `VER + TYPE + SEQ + LEN_L + LEN_H + PAYLOAD`，**不包含帧头 `AA 55`**；
- CRC 字段按低字节、高字节顺序发送。

解析器支持粘包、半包、超长帧丢弃和错误计数；不是 `AA 55` 开头的字节会进入文本 / JSON 行缓冲，遇到 CR/LF 后交给旧版解析逻辑。

### 帧类型

| Type | 名称 | 方向 | 负载 / 说明 |
|---|---|---|---|
| `0x01` | `HELLO` | 双向 | 设备主动上报或应答，负载为 ASCII 设备名 `STM32_HEALTH` |
| `0x02` | `PING` | App/Web→设备 | 空负载，设备回复 `PONG` |
| `0x03` | `PONG` | 设备→App/Web | 空负载 |
| `0x10` | `ENV_DATA` | 设备上报 | 固定 5 B：状态、温度 int16×100、湿度 uint16×100 |
| `0x11` | `VITALS_DATA` | 设备上报 | 固定 7 B：状态位、HR uint16×100、SpO₂ uint16×100、体温 int16×100 |
| `0x12` | `WAVE_DATA` | 设备上报 | 4 B 波形头 + N 个 int32 LE IR 样本 |
| `0x13` | `PARAMS` | 预留 | 当前固件仅保留类型定义，尚未形成正式参数帧 |
| `0x20` | `COMMAND` | App/Web→设备 | 目前实现子命令 `0x01 SET_TIME` |
| `0x21` | `WIFI_PROVISION` | App/Web→设备 | `[ssid_len][SSID][pwd_len][PASSWORD]` |
| `0x22` | `WIFI_STATUS` | 设备上报 | `[state][code][可选 IPv4 4B]` |
| `0x7F` | `ACK` | 设备→App/Web | 通常为 `[原TYPE][result_code]` |

### 数据负载细节

**ENV（0x10）**

```text
[valid:1] [temp_x100:int16 LE] [humidity_x100:uint16 LE]
```

**VITALS（0x11）状态位**

- `bit0 = 0x01`：心率 / 血氧测量有效；
- `bit1 = 0x02`：体温数据有效；
- `bit2 = 0x04`：检测到手指接触。

数值均放大 100 倍：

```text
[flags] [hr_x100:uint16 LE] [spo2_x100:uint16 LE] [body_temp_x100:int16 LE]
```

**WAVE（0x12）**

```text
[channel=0] [format=1(int32 LE)] [sample_rate_hz:uint16 LE=50]
[samples: N × int32 LE]
```

**Wi-Fi 配网（0x21）**

```text
[ssid_len:1] [SSID UTF-8] [pwd_len:1] [PASSWORD UTF-8]
```

- SSID 按 UTF-8 字节计，长度 1～32 B；
- 密码长度 0（开放网络）或 8～63 B；
- 设备立即回复 `ACK(0x7F)`，负载为 `[0x21, code]`；后续通过 `0x22` 异步上报状态。

**时间同步（0x20 / 子命令 0x01）**

```text
[0x01] [utc_offset_minutes:int16 LE] [unix_utc_seconds:uint32 LE]
```

总负载固定 7 B，时区范围 `-900 ~ +900` 分钟。设备返回通用 `ACK`，其中结果码为：

| Code | 含义 |
|---|---|
| `0` | 成功 / OK |
| `1` | 帧格式错误 |
| `2` | 数值超范围 |
| `3` | 不支持的子命令 |

### JSON 兼容行

设备仍会周期性发送如下 JSON 文本（实际数值由定点工具格式化，不依赖浮点 `printf`）：

```json
{"hr":72,"spo2":98,"env_temp":24.6,"humidity":55.2,"body_temp":33.4,"body_valid":1,"contact":1,"valid":1}
```

收到文本命令时，设备还可能在 JSON 中附加 `rx_seq`、`rx_bytes` 等调试字段。新功能以二进制帧为准，JSON 主要用于旧版 App 和快速调试。

---

## 串口 Shell

调试串口为 **USART1（PA9 TX / PA10 RX，115200 8N1）**，命令以回车结束。输入 `help` 可查看完整命令列表。常用命令：

```text
help
info
page dash
page clock
page esp
page info
reboot

esp8266 test
esp8266 status
esp8266 info
esp8266 scan
esp8266 connect "SSID" "PASSWORD"
esp8266 disconnect
esp8266 provision
esp8266 weather update
esp8266 weather locate
esp8266 weather loc 22.5431 114.0579
esp8266 weather auto on
esp8266 weather auto off

aht20 ...
max ...
adc ...
adc ntc
rtc ...
alarm ...
keytest
```

`weather loc <lat> <lon>` 会在本次运行中改用手动坐标并关闭自动定位；`weather auto on` 可重新启用 IP 定位。IP 定位依赖运营商出口，通常只能达到城市 / 区县级别，移动网络出口节点变化时可能出现城市级偏差，可使用手动坐标覆盖。

> TCP `8080` 连接是应用数据通道，不是 Shell。`esp8266 ...`、`page ...`、`rtc ...` 等命令应通过 USART1 串口或 DebugWeb 的串口终端发送。

---

## 实现备注与已知限制

- **Flash 分区**：链接脚本保留 `0x0801FC00` 开始的 1 KB 作为凭据页；若更换容量或重新分区，需同步修改链接脚本与 `ESP_CRED_FLASH_ADDR`。
- **无帧缓冲 UI**：ST7789V 页面直接绘制，仅保留约 640 B 的单行像素缓冲；页面切换动画通过裁剪区域和分带重绘实现。
- **禁止引入浮点格式化**：固件已关闭浮点 `printf` 支持，业务代码使用 [fixed_util.h](STM32_Health/Soucre/fixed_util.h) 做定点格式化和十进制解析，避免显著增加 Flash。
- **天气接口为明文 HTTP**：当前使用 `ip-api.com` 与 Open-Meteo 的 HTTP 接口，适合毕业设计与局域网调试；若迁移到公网产品或处理敏感信息，应改为 HTTPS 并评估 ESP8266 的资源与证书方案。
- **默认配网密码公开在源码中**：`HM-SETUP / 12345678` 仅用于初始配网热点，量产或公共环境使用时应修改默认密码或增加设备唯一标识。
- **凭据存储**：Wi-Fi 密码以可恢复形式保存在 ESP-AT Flash 和 STM32 Flash 凭据页中，不具备安全芯片级保护。
- **Android 明文流量**：为访问局域网 HTTP 调试服务和设备 Socket，Manifest 中保留 `usesCleartextTraffic="true"`。
- **仓库内容范围**：当前 Git 仓库跟踪三端源码、HAL 驱动和基础工程配置；根目录 APK、UI 设计稿与本地 HTML 分享包按“仅源码”方式加入 `.gitignore`，不进入提交。

---

## 常见问题

### 1. 串口反复出现 `ESP8266 no AT response` 或 `set STA+AP mode failed (3)`

先检查：

- PA2/PA3 是否接反、是否共地；
- ESP8266 供电和 EN/CH_PD 拉高是否正常；
- 模块波特率是否为 `115200`，AT 固件是否支持 `CWMODE`、`CIPMUX`、`CIPSERVER`、SNTP；
- 串口是否有 RX drop、UART error 计数增长。

固件仅在 AT 通道完全超时时判定模块离线；若收到 `ERROR`，说明链路仍有响应但命令执行失败。可使用 `esp8266 test`、`esp8266 info` 和 `adc` 等命令进一步定位。

### 2. App 自动发现找不到设备

- 确认手机和 ESP8266 在同一个热点 / 局域网，且没有开启 AP 隔离；
- 在串口查看设备 IP：`esp8266 info` 或 `esp8266 getip`；
- 改用“手动连接”输入该 IP 和端口 `8080`；
- 若设备处于 `HM-SETUP` 配网模式，手机必须先在系统 Wi-Fi 设置中连上 `HM-SETUP`，再连接 `192.168.4.1:8080`。

### 3. 天气一直失败或定位城市不对

- ESP8266 需要能够访问外网，而不只是连接到无互联网的手机热点；
- 串口执行 `esp8266 weather locate` 和 `esp8266 weather update` 查看诊断信息；
- 使用 `esp8266 weather loc <纬度> <经度>` 手动指定坐标；
- IP 定位结果取决于运营商出口，可能与实际位置相差一个城市或区县。

### 4. 重新烧录后 Wi-Fi 信息丢失

若烧录工具执行了全片擦除，STM32 末页的 `HMW1` 凭据记录也会被擦除；ESP-AT 自身 Flash 中的凭据可能仍在。可通过 App 重新配网，或执行一次：

```text
esp8266 connect "SSID" "PASSWORD"
```

### 5. DebugWeb 页面样式异常或仍显示旧版

8000 端口可能仍运行旧的 `server.py`。关闭旧进程后重新运行 `启动网页调试.bat`，再用 `Ctrl + F5` 强制刷新；若端口后移，请打开终端中实际输出的地址。

---

## 说明

本仓库为毕业设计与学习项目，硬件参数、算法精度和网络安全策略仍有改进空间。欢迎通过 Issue 记录复现步骤、串口日志、设备 IP / RSSI、帧 HEX（注意脱敏 Wi-Fi 密码）和构建版本信息。

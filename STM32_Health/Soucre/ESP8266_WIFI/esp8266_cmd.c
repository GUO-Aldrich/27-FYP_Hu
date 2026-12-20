/**
 * @file    esp8266_cmd.c
 * @brief   ESP8266 的 Letter Shell 命令实现
 *
 * 命令列表 (在 shell 中输入 "esp8266 help" 查看):
 *   test / send / echo / info        - 基础: 存活检测 / 原始指令 / 回显 / 固件版本
 *   status / mac / getip / ap / rssi - 查询: 连接状态 / MAC / IP / 信号强度
 *   mode / connect / disconnect      - 联网: 模式 / 连接 / 断开
 *   scan / dhcp                       - 辅助: 扫描 AP / DHCP 开关
 *
 * 实现要点:
 *   - 大部分子命令只需 "发指令 + 打印响应", 统一走驱动层 ESP_ExecAndPrint;
 *   - rssi / mac 需要解析响应文本, 走 ESP_SendAT_WaitResp 捕获后用静态解析函数提取;
 *   - test / info 保留带 "ESP> " 前缀的专用打印, 方便在混杂输出中辨认模块回复.
 */
#include "shell.h"
#include "esp8266.h"
#include "serial.h"      /* SHELL_ABORTED(): Ctrl+C 提前结束等待 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ========================== 帮助信息 ========================== */

static void print_esp8266_help(void)
{
    printf("Usage: esp8266 <cmd> [arg]\r\n");
    printf("  --- basic ---\r\n");
    printf("  test                 - Send 'AT' to check ESP alive\r\n");
    printf("  send <cmd>           - Send raw AT command, print response\r\n");
    printf("  cmd <AT+...>         - Build & send AT cmd from all remaining args\r\n");
    printf("  echo on|off          - Enable/disable AT echo (ATE1/ATE0)\r\n");
    printf("  info                 - Firmware version (AT+GMR)\r\n");
    printf("  --- query ---\r\n");
    printf("  status               - Connection status (AT+CWSTATE?)\r\n");
    printf("  mac                  - Station MAC address (AT+CIPSTAMAC?)\r\n");
    printf("  getip                - Station IP/gateway/mask (AT+CIPSTA?)\r\n");
    printf("  ap                   - All interface IPs (AT+CIFSR)\r\n");
    printf("  rssi                 - WiFi signal strength of current AP (AT+CWJAP?)\r\n");
    printf("  weather [update|locate|loc|auto] - Weather cache, IP locate, coords, auto mode\r\n");
    printf("  --- network ---\r\n");
    printf("  mode 1|2|3           - STA / AP / STA+AP (AT+CWMODE)\r\n");
    printf("  connect <ssid> <pwd> - Connect to WiFi as STA (AT+CWJAP)\r\n");
    printf("  provision            - Start SoftAP %s/%s for App provisioning\r\n",
           ESP_PROV_AP_SSID, ESP_PROV_AP_PASSWORD);
    printf("  disconnect           - Disconnect from AP (AT+CWQAP)\r\n");
    printf("  --- misc ---\r\n");
    printf("  scan                 - Scan nearby APs (AT+CWLAP)\r\n");
    printf("  dhcp on|off          - Enable/disable DHCP (AT+CWDHCP)\r\n");
    printf("  help                 - Show this help\r\n");
}

/* ========================== 响应解析辅助 ========================== */

/**
 * @brief  在 resp 中定位 marker, 提取其后第一个被双引号包围的字符串
 * @retval 提取到的字符数; 未找到返回 -1
 */
static int esp_extract_quoted(const char *resp, const char *marker, char *out, int out_len)
{
    const char *p = strstr(resp, marker);
    if (!p) return -1;
    p = strchr(p, '"');
    if (!p) return -1;
    p++;
    int i = 0;
    while (*p && *p != '"' && i < out_len - 1) out[i++] = *p++;
    out[i] = '\0';
    return i;
}

/**
 * @brief  从 line 起始位置起, 取第 comma_count 个逗号之后、到下一个逗号/行尾的字段
 * @note   用于解析 "+CWJAP:"ssid","bssid",ch,rssi" 这类逗号分隔的响应行
 * @retval 提取到的字符数; 逗号不够返回 -1
 */
static int esp_field_after_commas(const char *line, int comma_count, char *out, int out_len)
{
    const char *p = line;
    for (int i = 0; i < comma_count; i++)
    {
        p = strchr(p, ',');
        if (!p) return -1;
        p++;
    }
    int i = 0;
    while (*p && *p != ',' && *p != '\r' && *p != '\n' && i < out_len - 1) out[i++] = *p++;
    out[i] = '\0';
    return i;
}

/** @brief 把 HAL 状态翻译成简短字符串, 供命令层统一打印结果 */
static const char *esp_status_str(HAL_StatusTypeDef r)
{
    return (r == HAL_OK) ? "OK" : (r == HAL_ERROR) ? "ERROR" : "TIMEOUT";
}

/**
 * @brief  把 AT+CWSTATE 的状态码翻译成可读字符串
 * @note   状态码含义 (乐鑫 AT 固件):
 *           0 = 未连接 (idle)
 *           1 = 正在连接
 *           2 = 已连接并获取到 IP
 *           3 = 连接失败
 *           4 = 连接中 / 握手中 (未拿到 IP)
 */
static const char *esp_cwstate_str(int state)
{
    switch (state)
    {
        case 0: return "Idle (not connected)";
        case 1: return "Connecting...";
        case 2: return "Connected (got IP)";
        case 3: return "Connection failed";
        case 4: return "Connected (no IP / handshake)";
        default: return "Unknown";
    }
}

/** @brief 把 CWSTATE 数字码映射到 UI 使用的三态 */
static uint8_t esp_cwstate_to_ui(int state)
{
    if (state == 2) return ESP_WIFI_CONNECTED;
    if (state == 1 || state == 4) return ESP_WIFI_CONNECTING;
    return ESP_WIFI_OFF;   /* 0=空闲, 3=失败 */
}

/* ========================== 子命令: 基础 ========================== */

/** @brief AT 存活检测, 响应带 "ESP> " 前缀便于辨认 */
static int esp_do_test(void)
{
    ESP_RX_Flush();
    ESP_Printf("AT\r\n");

    char line[256];
    uint32_t start = HAL_GetTick();
    int found_ok = 0;

    while (HAL_GetTick() - start < 3000)
    {
        if (SHELL_ABORTED()) break;   /* Ctrl+C 立即结束等待 */
        while (ESP_RX_Available())
        {
            int n = ESP_RX_Read(line, sizeof(line) - 1);
            if (n > 0)
            {
                line[n] = '\0';
                printf("ESP> %s", line);
                if (strstr(line, "OK"))    { found_ok = 1; break; }
                if (strstr(line, "ERROR")) { break; }
            }
        }
        if (found_ok) break;
        HAL_Delay(10);
    }

    if (found_ok) printf("[ESP] AT test PASSED\r\n");
    else          printf("[ESP] AT test FAILED - check wiring / baudrate\r\n");
    return found_ok ? 0 : -1;
}

/** @brief 发送任意原始 AT 指令并打印响应 */
static int esp_do_send(int argc, char *argv[])
{
    if (argc < 3)
    {
        printf("usage: esp8266 send <AT_command>\r\n");
        return -1;
    }
    ESP_ExecAndPrint(argv[2], 5000);
    printf("\r\n[ESP] response done\r\n");
    return 0;
}

/**
 * @brief  拼接所有剩余参数为一条完整 AT 命令, 发送并打印响应
 * @note   与 send 的区别: cmd 把 argv[2]..argv[argc-1] 全部用空格拼起来,
 *         适合 shell 因空格把一条 AT 指令拆成多个参数的场景, 例如:
 *           esp8266 cmd AT+CIPSEND=0 12
 *         会拼成 "AT+CIPSEND=0 12" 后再发送
 */
static int esp_do_cmd(int argc, char *argv[])
{
    if (argc < 3)
    {
        printf("usage: esp8266 cmd <AT+...>   (all args joined with spaces)\r\n");
        return -1;
    }

    char cmd_buf[256];
    size_t pos = 0;

    for (int i = 2; i < argc && pos < sizeof(cmd_buf) - 1; i++)
    {
        if (i > 2)
        {
            if (pos < sizeof(cmd_buf) - 1) cmd_buf[pos++] = ' ';
        }
        size_t len = strlen(argv[i]);
        if (pos + len >= sizeof(cmd_buf) - 1)
        {
            len = sizeof(cmd_buf) - 1 - pos;
        }
        memcpy(cmd_buf + pos, argv[i], len);
        pos += len;
    }
    cmd_buf[pos] = '\0';

    printf("[ESP] TX: %s\r\n", cmd_buf);
    HAL_StatusTypeDef r = ESP_ExecAndPrint(cmd_buf, 5000);
    printf("\r\n[ESP] %s\r\n", esp_status_str(r));
    return (r == HAL_OK) ? 0 : -1;
}

/** @brief 开/关 AT 回显 (ATE1 / ATE0) */
static int esp_do_echo(int argc, char *argv[])
{
    const char *cmd = "ATE0";
    if (argc >= 3 && strcmp(argv[2], "on") == 0) cmd = "ATE1";
    HAL_StatusTypeDef r = ESP_ExecAndPrint(cmd, 2000);
    printf("[ESP] %s -> %s\r\n", cmd, esp_status_str(r));
    return (r == HAL_OK) ? 0 : -1;
}

/** @brief 固件版本信息 (AT+GMR), 响应带 "ESP> " 前缀 */
static int esp_do_info(void)
{
    ESP_RX_Flush();
    ESP_Printf("AT+GMR\r\n");

    char line[256];
    uint32_t start = HAL_GetTick();
    int got_ver = 0;

    while (HAL_GetTick() - start < 3000)
    {
        if (SHELL_ABORTED()) break;   /* Ctrl+C 立即结束等待 */
        while (ESP_RX_Available())
        {
            int n = ESP_RX_Read(line, sizeof(line) - 1);
            if (n > 0)
            {
                line[n] = '\0';
                printf("ESP> %s", line);
                if (strstr(line, "AT version")) got_ver = 1;
                if (strstr(line, "OK") && got_ver) { start = 0; break; }
            }
        }
        if (start == 0) break;
        HAL_Delay(10);
    }
    return got_ver ? 0 : -1;
}

/* ========================== 子命令: 查询 ========================== */

/**
 * @brief  连接状态 (AT+CWSTATE?) — 解析状态码并翻译成可读文本
 * @note   响应格式: +CWSTATE:<state>[,"<ssid>"]
 */
static int esp_do_status(void)
{
    char resp[256];
    HAL_StatusTypeDef r = ESP_SendAT_WaitResp("AT+CWSTATE?", "OK", resp, sizeof(resp), 3000);
    printf("%s", resp);   /* 先打印原始响应 */

    const char *line = strstr(resp, "+CWSTATE:");
    if (line)
    {
        const char *p = strchr(line, ':');
        int state = p ? atoi(p + 1) : -1;
        printf("[ESP] State %d: %s\r\n", state, esp_cwstate_str(state));
        if (state >= 0)
        {
            ESP_SetWifiState(esp_cwstate_to_ui(state));
        }
    }
    else
    {
        printf("[ESP] failed to parse CWSTATE response\r\n");
    }

    if (ESP_TcpServerUp())
    {
        int id = ESP_TcpClientId();
        if (id >= 0)
            printf("[ESP] TCP server port %u, App connected (link %d)\r\n",
                   ESP_TCP_PORT, id);
        else
            printf("[ESP] TCP server port %u, no App connected\r\n", ESP_TCP_PORT);
    }
    else
    {
        printf("[ESP] TCP server not started yet (auto task retries)\r\n");
    }

    printf("[ESP] RX drop=%lu, UART errors=%lu\r\n",
           (unsigned long)ESP_GetRxDropCount(),
           (unsigned long)ESP_GetUartErrorCount());

    return (r == HAL_OK) ? 0 : -1;
}

/**
 * @brief  查询当前连接 AP 的信号强度 (RSSI, 单位 dBm)
 * @note   AT+CWJAP? 响应格式: +CWJAP:"ssid","bssid",channel,rssi
 *         解析失败时仍会打印原始响应, 便于人工查看
 */
static int esp_do_rssi(void)
{
    char resp[512];
    HAL_StatusTypeDef r = ESP_SendAT_WaitResp("AT+CWJAP?", "OK", resp, sizeof(resp), 4000);
    printf("%s", resp);   /* 先打印原始响应 */

    const char *line = strstr(resp, "+CWJAP:");
    if (line)
    {
        const char *val = strchr(line, ':');          /* 跳过 "+CWJAP" 头 */
        val = val ? val + 1 : line;

        char f_ssid[64], f_rssi[16];
        int got_rssi = esp_field_after_commas(val, 3, f_rssi, sizeof(f_rssi)); /* 第 4 个字段 */
        if (got_rssi > 0)
        {
            esp_field_after_commas(val, 0, f_ssid, sizeof(f_ssid));             /* 第 1 个字段 (带引号) */

            char *ssid = f_ssid;
            if (*ssid == '"') ssid++;
            char *q = strchr(ssid, '"');
            if (q) *q = '\0';

            printf("[ESP] SSID: %s, RSSI: %d dBm\r\n", ssid, atoi(f_rssi));
        }
    }
    return (r == HAL_OK) ? 0 : -1;
}

/**
 * @brief  查询 Station MAC 地址 (AT+CIPSTAMAC?)
 * @note   响应格式: +CIPSTAMAC:"xx:xx:xx:xx:xx:xx"
 */
static int esp_do_mac(void)
{
    char resp[256];
    HAL_StatusTypeDef r = ESP_SendAT_WaitResp("AT+CIPSTAMAC?", "OK", resp, sizeof(resp), 3000);
    printf("%s", resp);   /* 先打印原始响应 */

    char mac[32];
    if (esp_extract_quoted(resp, "+CIPSTAMAC:", mac, sizeof(mac)) > 0)
        printf("[ESP] Station MAC: %s\r\n", mac);
    return (r == HAL_OK) ? 0 : -1;
}

/**
 * @brief  Station IP / 网关 / 子网掩码 (AT+CIPSTA?)
 * @note   响应格式:
 *           +CIPSTA:ip:"x.x.x.x"
 *           +CIPSTA:gateway:"x.x.x.x"
 *           +CIPSTA:netmask:"x.x.x.x"
 *         IP 为 0.0.0.0 表示尚未连上 AP / 未拿到 IP (非 getip 本身故障)
 */
static int esp_do_getip(void)
{
    char resp[384];
    HAL_StatusTypeDef r = ESP_SendAT_WaitResp("AT+CIPSTA?", "OK", resp, sizeof(resp), 3000);
    printf("%s", resp);   /* 先打印原始响应 */

    char ip[32], gw[32], mask[32];
    if (esp_extract_quoted(resp, "+CIPSTA:ip:", ip, sizeof(ip)) > 0)
    {
        esp_extract_quoted(resp, "+CIPSTA:gateway:", gw, sizeof(gw));
        esp_extract_quoted(resp, "+CIPSTA:netmask:", mask, sizeof(mask));
        printf("[ESP] IP: %s  Gateway: %s  Netmask: %s\r\n", ip, gw, mask);

        if (strcmp(ip, "0.0.0.0") == 0)
            printf("[ESP] No valid IP - ESP is not connected to AP (try 'connect <ssid> <pwd>')\r\n");
    }
    else
    {
        printf("[ESP] failed to parse CIPSTA response\r\n");
    }
    return (r == HAL_OK) ? 0 : -1;
}

/**
 * @brief  所有接口的 IP 信息 (AT+CIFSR, 含 STA 与 AP)
 * @note   响应格式:
 *           +CIFSR:STAIP,"x.x.x.x"
 *           +CIFSR:STAMAC,"xx:xx:..."
 *           +CIFSR:APIP,"x.x.x.x"
 *           +CIFSR:APMAC,"xx:xx:..."
 */
static int esp_do_ap(void)
{
    char resp[512];
    HAL_StatusTypeDef r = ESP_SendAT_WaitResp("AT+CIFSR", "OK", resp, sizeof(resp), 3000);
    printf("%s", resp);   /* 先打印原始响应 */

    char sta_ip[32], sta_mac[32], ap_ip[32], ap_mac[32];
    int any = 0;
    if (esp_extract_quoted(resp, "+CIFSR:STAIP", sta_ip, sizeof(sta_ip)) > 0)    { printf("[ESP] STA IP:  %s\r\n", sta_ip); any = 1; }
    if (esp_extract_quoted(resp, "+CIFSR:STAMAC", sta_mac, sizeof(sta_mac)) > 0) { printf("[ESP] STA MAC: %s\r\n", sta_mac); any = 1; }
    if (esp_extract_quoted(resp, "+CIFSR:APIP", ap_ip, sizeof(ap_ip)) > 0)       { printf("[ESP] AP  IP:  %s\r\n", ap_ip); any = 1; }
    if (esp_extract_quoted(resp, "+CIFSR:APMAC", ap_mac, sizeof(ap_mac)) > 0)    { printf("[ESP] AP  MAC: %s\r\n", ap_mac); any = 1; }

    if (!any) printf("[ESP] CIFSR parse failed (see raw response above)\r\n");
    return (r == HAL_OK) ? 0 : -1;
}

/* ========================== 子命令: 天气 ========================== */

static const char *esp_weather_source_name(uint8_t source)
{
    if (source == ESP_WX_LOC_SRC_IP)
    {
        return "ip";
    }
    if (source == ESP_WX_LOC_SRC_MANUAL)
    {
        return "manual";
    }
    return "default";
}

static void esp_print_weather(void)
{
    ESP_Weather_t wx;
    char lat[16];
    char lon[16];
    int temp_abs;

    ESP_WeatherGetLocation(lat, sizeof(lat), lon, sizeof(lon));
    ESP_GetWeather(&wx);

    printf("[WX] location=%s,%s source=%s auto=%s updated=%s\r\n",
           lat, lon,
           esp_weather_source_name(ESP_WeatherLocationSource()),
           ESP_WeatherAutoLocateEnabled() ? "on" : "off",
           wx.obs_time);

    if (wx.version == 0U)
    {
        printf("[WX] no weather data yet; run: esp8266 weather update\r\n");
        return;
    }

    temp_abs = (wx.temp_x10 < 0) ? -wx.temp_x10 : wx.temp_x10;
    printf("[WX] temp=%s%d.%dC humidity=%u%% code=%u",
           (wx.temp_x10 < 0) ? "-" : "",
           temp_abs / 10, temp_abs % 10,
           (unsigned)wx.humidity, (unsigned)wx.code);

    if (wx.wind_x10 != ESP_WX_WIND_INVALID_X10)
    {
        printf(" wind=%u.%01um/s",
               (unsigned)(wx.wind_x10 / 10U),
               (unsigned)(wx.wind_x10 % 10U));
    }
    printf("\r\n");
}

/** @brief 查询缓存、立即更新或设置经纬度 */
static int esp_do_weather(int argc, char *argv[])
{
    if (argc >= 3 && strcmp(argv[2], "update") == 0)
    {
        HAL_StatusTypeDef r;

        printf("[WX] updating from Open-Meteo over HTTP...\r\n");
        r = ESP_WeatherUpdate();
        esp_print_weather();
        return (r == HAL_OK) ? 0 : -1;
    }

    if (argc >= 3 && strcmp(argv[2], "locate") == 0)
    {
        HAL_StatusTypeDef r;

        printf("[LOC] requesting city-level location from IP...\r\n");
        r = ESP_WeatherLocate();
        esp_print_weather();
        return (r == HAL_OK) ? 0 : -1;
    }

    if (argc >= 3 && strcmp(argv[2], "auto") == 0)
    {
        uint8_t enable = 1U;

        if (argc >= 4)
        {
            if (strcmp(argv[3], "on") == 0 || strcmp(argv[3], "1") == 0)
            {
                enable = 1U;
            }
            else if (strcmp(argv[3], "off") == 0 ||
                     strcmp(argv[3], "0") == 0)
            {
                enable = 0U;
            }
            else
            {
                printf("usage: esp8266 weather auto [on|off]\r\n");
                return -1;
            }
        }
        else
        {
            printf("[LOC] auto locate currently %s\r\n",
                   ESP_WeatherAutoLocateEnabled() ? "on" : "off");
            printf("usage: esp8266 weather auto on|off\r\n");
            return 0;
        }

        ESP_WeatherSetAutoLocate(enable);
        printf("[LOC] auto locate %s\r\n", enable ? "enabled" : "disabled");
        if (enable != 0U)
        {
            printf("[LOC] next 'weather update' or periodic cycle will locate\r\n");
        }
        esp_print_weather();
        return 0;
    }

    if (argc >= 3 && strcmp(argv[2], "loc") == 0)
    {
        HAL_StatusTypeDef r;

        if (argc < 5)
        {
            char lat[16];
            char lon[16];

            ESP_WeatherGetLocation(lat, sizeof(lat), lon, sizeof(lon));
            printf("usage: esp8266 weather loc <latitude> <longitude>\r\n");
            printf("current: %s,%s source=%s\r\n", lat, lon,
                   esp_weather_source_name(ESP_WeatherLocationSource()));
            return -1;
        }

        r = ESP_WeatherSetLocation(argv[3], argv[4]);
        if (r != HAL_OK)
        {
            printf("invalid coordinates: %s,%s\r\n", argv[3], argv[4]);
            return -1;
        }

        printf("[WX] manual location set; auto IP locate disabled this boot\r\n");
        esp_print_weather();
        return 0;
    }

    esp_print_weather();
    return 0;
}

/* ========================== 子命令: 联网 ========================== */

/** @brief 设置 WiFi 模式: 1=STA, 2=AP, 3=STA+AP */
static int esp_do_mode(int argc, char *argv[])
{
    int mode = 1;
    if (argc >= 3) mode = atoi(argv[2]);
    if (mode < 1 || mode > 3)
    {
        printf("mode must be 1 (STA), 2 (AP), or 3 (STA+AP)\r\n");
        return -1;
    }
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+CWMODE=%d", mode);
    HAL_StatusTypeDef r = ESP_ExecAndPrint(cmd, 2000);
    printf("[ESP] %s -> %s\r\n", cmd, esp_status_str(r));
    return (r == HAL_OK) ? 0 : -1;
}

/** @brief 以 STA 模式连接到指定 WiFi: 先切 STA 模式, 再发 AT+CWJAP */
static int esp_do_connect(int argc, char *argv[])
{
    if (argc < 4)
    {
        printf("usage: esp8266 connect <ssid> <pwd>\r\n");
        return -1;
    }

    ESP_SetWifiState(ESP_WIFI_CONNECTING);
    ESP_SetSsid(argv[2]);   /* 连接期间先在信息页显示目标 SSID */
    ESP_SaveWifiCredential(argv[2], argv[3]); /* 供状态机后续断线重连 */
    printf("[ESP] Setting STA mode...\r\n");
    HAL_StatusTypeDef r = ESP_ExecAndPrint("AT+CWMODE=1", 2000);
    if (r != HAL_OK)
    {
        printf("[ESP] mode set failed\r\n");
        ESP_SetWifiState(ESP_WIFI_OFF);
        return -1;
    }

    printf("[ESP] Connecting to SSID: %s ...\r\n", argv[2]);
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"", argv[2], argv[3]);
    r = ESP_ExecAndPrint(cmd, 15000);
    printf("[ESP] connect -> %s\r\n",
           r == HAL_OK ? "OK (got IP)" : r == HAL_ERROR ? "ERROR (bad pwd/ssid)" : "TIMEOUT");

    if (r == HAL_OK)
    {
        ESP_SetWifiState(ESP_WIFI_CONNECTED);

        /* CWJAP 返回 OK 后立即取一次 CIPSTA/CWJAP, 避免 UI 继续显示 0.0.0.0;
           若个别固件 DHCP 稍慢导致本次无 IP, ESP_NetTask 仍会继续重试。 */
        if (ESP_RefreshNetworkInfo() != 0)
        {
            printf("[ESP] associated, IP not ready yet; background task will retry\r\n");
        }
    }
    else if (r == HAL_ERROR)
    {
        ESP_SetWifiState(ESP_WIFI_OFF);
    }
    /* 超时时保留 CONNECTING: 模块可能稍后连上, 由 WIFI GOT IP 异步 URC 更新 */

    return (r == HAL_OK) ? 0 : -1;
}

/** @brief 启动 SoftAP 配网模式; 实际 CWMODE/CWSAP/Server 由后台状态机完成 */
static int esp_do_provision(void)
{
    ESP_EnterProvisioning();
    printf("[ESP] Provisioning requested. AP SSID=%s password=%s\r\n",
           ESP_PROV_AP_SSID, ESP_PROV_AP_PASSWORD);
    printf("[ESP] Connect phone to AP, then use App at %s:%u\r\n",
           ESP_PROV_AP_IPV4, (unsigned)ESP_PROV_TCP_PORT);
    return 0;
}

/** @brief 断开当前 AP 连接 (AT+CWQAP) */
static int esp_do_disconnect(void)
{
    HAL_StatusTypeDef r = ESP_ExecAndPrint("AT+CWQAP", 3000);
    ESP_SetWifiState(ESP_WIFI_OFF);   /* 用户主动断开, 立即更新 UI; URC 会再次确认 */
    printf("[ESP] disconnect -> %s\r\n", esp_status_str(r));
    return (r == HAL_OK) ? 0 : -1;
}

/* ========================== 子命令: 辅助 ========================== */

/** @brief 扫描附近 AP (AT+CWLAP, 耗时较长) */
static int esp_do_scan(void)
{
    printf("[ESP] Scanning WiFi APs (this takes 3~5s)...\r\n");
    HAL_StatusTypeDef r = ESP_ExecAndPrint("AT+CWLAP", 8000);
    return (r != HAL_TIMEOUT) ? 0 : -1;
}

/** @brief 开/关 DHCP (AT+CWDHCP=<enable>,1) */
static int esp_do_dhcp(int argc, char *argv[])
{
    int enable = 1;
    if (argc >= 3 && strcmp(argv[2], "off") == 0) enable = 0;

    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+CWDHCP=%d,1", enable);
    HAL_StatusTypeDef r = ESP_ExecAndPrint(cmd, 2000);
    printf("[ESP] %s -> %s\r\n", cmd, esp_status_str(r));
    return (r == HAL_OK) ? 0 : -1;
}

/* ========================== 命令分发 ========================== */

static int cmd_esp8266(int argc, char *argv[])
{
    if (argc < 2)
    {
        print_esp8266_help();
        return -1;
    }

    if (strcmp(argv[1], "help") == 0)  { print_esp8266_help(); return 0; }

    /* basic */
    if (strcmp(argv[1], "test") == 0)  return esp_do_test();
    if (strcmp(argv[1], "send") == 0)  return esp_do_send(argc, argv);
    if (strcmp(argv[1], "cmd") == 0)   return esp_do_cmd(argc, argv);
    if (strcmp(argv[1], "echo") == 0)  return esp_do_echo(argc, argv);
    if (strcmp(argv[1], "info") == 0)  return esp_do_info();

    /* query */
    if (strcmp(argv[1], "status") == 0) return esp_do_status();
    if (strcmp(argv[1], "mac") == 0)    return esp_do_mac();
    if (strcmp(argv[1], "getip") == 0)  return esp_do_getip();
    if (strcmp(argv[1], "ap") == 0)     return esp_do_ap();
    if (strcmp(argv[1], "rssi") == 0)   return esp_do_rssi();
    if (strcmp(argv[1], "weather") == 0) return esp_do_weather(argc, argv);

    /* network */
    if (strcmp(argv[1], "mode") == 0)       return esp_do_mode(argc, argv);
    if (strcmp(argv[1], "connect") == 0)    return esp_do_connect(argc, argv);
    if (strcmp(argv[1], "provision") == 0) return esp_do_provision();
    if (strcmp(argv[1], "disconnect") == 0) return esp_do_disconnect();

    /* misc */
    if (strcmp(argv[1], "scan") == 0) return esp_do_scan();
    if (strcmp(argv[1], "dhcp") == 0) return esp_do_dhcp(argc, argv);

    printf("Unknown subcmd: %s\r\n", argv[1]);
    print_esp8266_help();
    return -1;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) | SHELL_CMD_DISABLE_RETURN,
                 esp8266, cmd_esp8266, ESP8266 WiFi module control);
/**
 * @file    esp_ui.c
 * @brief   ESP8266 WiFi / TCP 链路信息页 (320x240 横屏, 蓝紫链路控制台)
 *
 * 与 SYS/INFO 页共用深空底、HUD 角标、像素字和底部按键条, 但本页用
 * "WIFI -> SERVER -> APP" 三节点流水线和端点条作为差异化视觉结构。
 *
 * 数据来源:
 *   - WiFi/IP/SSID/RSSI : esp8266.c 的状态机与 AT+CWJAP? 周期查询缓存;
 *   - TCP/Client        : AT 配置及 URC 维护的 link 状态;
 *   - 本文件只读取缓存, 不直接发送 AT 指令, 因此 EspUI_Update() 不阻塞。
 *
 * 字体注意:
 *   - 6x8 字库的小写 x/y/z 等字形不适合信息显示, SSID 统一转大写;
 *   - '_' 码位被做成箭头图形, SSID 中的下划线改用手画横线。
 */
#include "esp_ui.h"
#include "esp8266.h"
#include "st7789v.h"
#include <stdio.h>
#include <string.h>

/* ======================== 颜色主题 (RGB565) ======================== */

#define ESP_UI_BG          0x08C4U  /* #081B24 深空蓝底 */
#define ESP_UI_PANEL       0x0926U  /* #0C2630 卡片底色 */
#define ESP_UI_INNER       0x00A3U  /* #07151B 节点/端点内嵌底 */
#define ESP_UI_LINE        0x1A0AU  /* #1C4250 边框/分隔线 */
#define ESP_UI_BLUE        0x4D3FU  /* #4DA6FF 网络链路主色 */
#define ESP_UI_VIOLET      0xB47FU  /* #B58CFF SSID / 标识色 */
#define ESP_UI_GREEN       0x47F1U  /* #45FF8A 在线/良好 */
#define ESP_UI_AMBER       0xFE07U  /* #FFC23B 等待/一般 */
#define ESP_UI_PINK        0xFA6FU  /* #FF4D7D 离线/弱信号 */
#define ESP_UI_WHITE       0xEFDFU  /* #E8FBFF 主文字 */
#define ESP_UI_MUTED       0x7CF5U  /* #7F9FAB 次要文字 */

/* ======================== 布局常量 (320x240) ======================== */

#define SCR_W              320U

#define HERO_X             5U
#define HERO_Y             22U
#define HERO_W             310U
#define HERO_H             58U

#define LINK_X             5U
#define LINK_Y             84U
#define LINK_W             310U
#define LINK_H             132U

#define NODE_W             88U
#define NODE_H             30U
#define NODE_Y             101U

#define SSID_X             138U
#define SSID_Y             62U
#define SSID_MAX_CHARS     28U    /* 28 * 6 = 168px, 位于 IP 右半区 */

#define IP_VALUE_X         112U
#define IP_VALUE_Y         38U

#define RSSI_X             221U
#define RSSI_Y             157U
#define RSSI_QUALITY_Y     177U

#define ENDPOINT_X         11U
#define ENDPOINT_Y         189U
#define ENDPOINT_W         298U
#define ENDPOINT_H         18U
#define ENDPOINT_VAL_X     72U
#define ENDPOINT_VAL_Y     194U
#define ENDPOINT_RIGHT_X   304U

#define FOOTER_LINE_Y      220U
#define FOOTER_TEXT_Y      225U

#define UART_BAUD_TEXT     "USART2 115200"  /* 与 usart.c 中 USART2 配置一致 */

/* ======================== 变化检测缓存 ======================== */

static uint8_t last_wifi_state = 0xFFU;
static uint8_t last_server_up = 0xFFU;
static uint8_t last_tcp_ready = 0xFFU;
static int     last_client_id = -99;
static int     last_channel = ESP_CHANNEL_INVALID;
static uint8_t last_channel_wifi = 0xFFU;
static int     last_rssi = ESP_RSSI_INVALID;
static uint8_t last_rssi_wifi = 0xFFU;
static uint8_t last_ap_active = 0xFFU;

static char last_ip[20] = "";
static char last_ssid[ESP_SSID_MAX_LEN + 1U] = "";
static char last_endpoint[32] = "";

/* ------------------------------------------------------------------ */
/*  小工具                                                              */
/* ------------------------------------------------------------------ */

typedef struct
{
    const char *text;
    uint16_t    color;
} esp_view_t;

static uint16_t esp_wifi_color(uint8_t state)
{
    if (state == ESP_WIFI_CONNECTED)  return ESP_UI_GREEN;
    if (state == ESP_WIFI_CONNECTING) return ESP_UI_AMBER;
    return ESP_UI_PINK;
}

static const char *esp_wifi_word(uint8_t state)
{
    if (state == ESP_WIFI_CONNECTED)  return "ONLINE";
    if (state == ESP_WIFI_CONNECTING) return "LINKING";
    return "OFFLINE";
}

static void draw_right_string(uint16_t right_x, uint16_t y,
                              const char *str, uint16_t fg, uint16_t bg)
{
    uint16_t x = (uint16_t)(right_x - (uint16_t)strlen(str) * 6U);
    LCD_WriteString(x, y, str, fg, bg, 1U);
}

static void draw_hud_panel(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           uint16_t accent)
{
    LCD_DrawFillRect(x, y, w, h, ESP_UI_PANEL);
    LCD_DrawRect(x, y, w, h, ESP_UI_LINE);

    /* 左上 / 右下 HUD 角标 */
    LCD_DrawHLine(x, y, 8U, accent);
    LCD_DrawVLine(x, y, 8U, accent);
    LCD_DrawHLine((uint16_t)(x + w - 8U), (uint16_t)(y + h - 1U), 8U, accent);
    LCD_DrawVLine((uint16_t)(x + w - 1U), (uint16_t)(y + h - 8U), 8U, accent);
}

static void draw_key_hint(uint16_t x, char key, const char *name, uint8_t active)
{
    uint16_t border = active ? ESP_UI_BLUE : ESP_UI_LINE;

    LCD_DrawFillRect(x, 224U, 11U, 10U, ESP_UI_PANEL);
    LCD_DrawRect(x, 224U, 11U, 10U, border);
    LCD_WriteChar((uint16_t)(x + 2U), FOOTER_TEXT_Y, key,
                  ESP_UI_BLUE, ESP_UI_PANEL, 1U);
    LCD_WriteString((uint16_t)(x + 13U), FOOTER_TEXT_Y, name,
                    ESP_UI_MUTED, ESP_UI_BG, 1U);
}

/* ------------------------------------------------------------------ */
/*  静态框架                                                            */
/* ------------------------------------------------------------------ */

static void draw_header_frame(void)
{
    LCD_DrawFillRect(0U, 0U, SCR_W, 18U, ESP_UI_PANEL);
    LCD_DrawHLine(0U, 18U, SCR_W, ESP_UI_LINE);
    LCD_DrawHLine(0U, 18U, 72U, ESP_UI_BLUE);

    /* 递增信号柱 Logo: 第四柱用紫色, 与 SYS/INFO 的三色块区分 */
    LCD_DrawFillRect(6U,  11U, 2U, 3U,  ESP_UI_BLUE);
    LCD_DrawFillRect(9U,  8U,  2U, 6U,  ESP_UI_BLUE);
    LCD_DrawFillRect(12U, 5U,  2U, 9U,  ESP_UI_BLUE);
    LCD_DrawFillRect(15U, 3U,  2U, 11U, ESP_UI_VIOLET);

    LCD_WriteString(22U, 5U, "WIFI/LINK", ESP_UI_WHITE, ESP_UI_PANEL, 1U);
    LCD_WriteString(297U, 5U, "3/4", ESP_UI_MUTED, ESP_UI_PANEL, 1U);
}

static void draw_hero_frame(void)
{
    draw_hud_panel(HERO_X, HERO_Y, HERO_W, HERO_H, ESP_UI_BLUE);

    LCD_WriteString(11U, 28U, "WIFI STATE", ESP_UI_BLUE, ESP_UI_PANEL, 1U);
    LCD_WriteString(11U, 62U, "2.4GHZ STA", ESP_UI_MUTED, ESP_UI_PANEL, 1U);

    LCD_DrawVLine(103U, 29U, 43U, ESP_UI_LINE);

    LCD_WriteString(112U, 28U, "IPV4 ADDRESS", ESP_UI_BLUE, ESP_UI_PANEL, 1U);
    LCD_WriteString(112U, 62U, "SSID", ESP_UI_MUTED, ESP_UI_PANEL, 1U);
}

static void draw_pipeline_frame(void)
{
    static const uint16_t node_x[3] = {11U, 116U, 221U};
    static const char *node_title[3] = {"01 WIFI", "02 SERVER", "03 APP"};
    uint8_t i;

    draw_hud_panel(LINK_X, LINK_Y, LINK_W, LINK_H, ESP_UI_BLUE);

    LCD_WriteString(11U, 90U, "LINK PIPELINE", ESP_UI_BLUE, ESP_UI_PANEL, 1U);
    draw_right_string(309U, 90U, UART_BAUD_TEXT, ESP_UI_MUTED, ESP_UI_PANEL);

    for (i = 0U; i < 3U; i++)
    {
        uint16_t x = node_x[i];

        LCD_DrawFillRect(x, NODE_Y, NODE_W, NODE_H, ESP_UI_INNER);
        LCD_DrawRect(x, NODE_Y, NODE_W, NODE_H, ESP_UI_LINE);
        LCD_WriteString((uint16_t)(x + 7U), 106U, node_title[i],
                        ESP_UI_MUTED, ESP_UI_INNER, 1U);
    }

    /* 节点间连接线和箭头 */
    LCD_DrawHLine(101U, 116U, 11U, ESP_UI_LINE);
    LCD_DrawFillRect(112U, 114U, 1U, 1U, ESP_UI_MUTED);
    LCD_DrawFillRect(113U, 115U, 1U, 1U, ESP_UI_MUTED);
    LCD_DrawFillRect(113U, 117U, 1U, 1U, ESP_UI_MUTED);
    LCD_DrawFillRect(112U, 118U, 1U, 1U, ESP_UI_MUTED);

    LCD_DrawHLine(206U, 116U, 11U, ESP_UI_LINE);
    LCD_DrawFillRect(217U, 114U, 1U, 1U, ESP_UI_MUTED);
    LCD_DrawFillRect(218U, 115U, 1U, 1U, ESP_UI_MUTED);
    LCD_DrawFillRect(218U, 117U, 1U, 1U, ESP_UI_MUTED);
    LCD_DrawFillRect(217U, 118U, 1U, 1U, ESP_UI_MUTED);

    LCD_DrawHLine(11U, 139U, 298U, ESP_UI_LINE);

    /* 三个指标块的静态标签 */
    LCD_WriteString(11U, 147U, "TCP PORT", ESP_UI_MUTED, ESP_UI_PANEL, 1U);
    LCD_WriteString(116U, 147U, "CHANNEL", ESP_UI_MUTED, ESP_UI_PANEL, 1U);
    LCD_WriteString(RSSI_X, 147U, "RSSI DBM", ESP_UI_MUTED, ESP_UI_PANEL, 1U);

    LCD_WriteString(11U, 177U, "SERVER PORT", ESP_UI_MUTED, ESP_UI_PANEL, 1U);
    LCD_WriteString(116U, 177U, "2.4GHZ BAND", ESP_UI_MUTED, ESP_UI_PANEL, 1U);

    /* TCP 端口固定, 直接绘制 */
    {
        char port_text[8];
        snprintf(port_text, sizeof(port_text), "%u",
                 (unsigned)ESP_GetTcpPort());
        LCD_WriteString(11U, 157U, port_text,
                        ESP_UI_WHITE, ESP_UI_PANEL, 2U);
    }

    /* ENDPOINT 条 */
    LCD_DrawFillRect(ENDPOINT_X, ENDPOINT_Y, ENDPOINT_W, ENDPOINT_H,
                     ESP_UI_INNER);
    LCD_DrawRect(ENDPOINT_X, ENDPOINT_Y, ENDPOINT_W, ENDPOINT_H,
                 ESP_UI_LINE);
    LCD_WriteString(16U, ENDPOINT_VAL_Y, "ENDPOINT",
                    ESP_UI_BLUE, ESP_UI_INNER, 1U);
}

static void draw_footer_frame(void)
{
    LCD_DrawHLine(0U, FOOTER_LINE_Y, SCR_W, ESP_UI_LINE);
    LCD_DrawHLine(0U, (uint16_t)(FOOTER_LINE_Y - 1U), 74U, ESP_UI_BLUE);
    LCD_DrawHLine(0U, FOOTER_LINE_Y, 74U, ESP_UI_BLUE);

    draw_key_hint(50U, 'B', "NEXT", 1U);
    draw_key_hint(5U,  'C', "PREV", 0U);
    LCD_DrawFillRect(262U, 228U, 11U, 3U, ESP_UI_LINE);
    LCD_DrawFillRect(276U, 228U, 11U, 3U, ESP_UI_LINE);
    LCD_DrawFillRect(290U, 228U, 11U, 3U, ESP_UI_BLUE);
    LCD_DrawFillRect(304U, 228U, 11U, 3U, ESP_UI_LINE);
}

/* ------------------------------------------------------------------ */
/*  动态字段                                                            */
/* ------------------------------------------------------------------ */

static void render_header_state(const char *word, uint16_t color)
{
    uint16_t text_x = (uint16_t)(291U - (uint16_t)strlen(word) * 6U);

    LCD_DrawFillRect(236U, 3U, 59U, 12U, ESP_UI_PANEL);
    LCD_DrawFillRect((uint16_t)(text_x - 7U), 7U, 3U, 3U, color);
    LCD_WriteString(text_x, 5U, word, color, ESP_UI_PANEL, 1U);
}

static void render_hero_state(const char *word, uint16_t color)
{
    LCD_DrawFillRect(10U, 36U, 90U, 18U, ESP_UI_PANEL);
    LCD_WriteString(11U, IP_VALUE_Y, word, color, ESP_UI_PANEL, 2U);
}

static void render_band_subtitle(uint8_t ap_active)
{
    LCD_DrawFillRect(10U, 61U, 92U, 11U, ESP_UI_PANEL);

    if (ap_active)
    {
        /* 配网热点密码固定显示在左下卡, 方便现场直接输入。 */
        LCD_WriteString(11U, 62U, "PWD:" ESP_PROV_AP_PASSWORD,
                        ESP_UI_VIOLET, ESP_UI_PANEL, 1U);
    }
    else
    {
        LCD_WriteString(11U, 62U, "2.4GHZ STA",
                        ESP_UI_MUTED, ESP_UI_PANEL, 1U);
    }
}

static void render_ip_value(const char *ip_addr)
{
    uint16_t color = (strcmp(ip_addr, "0.0.0.0") == 0)
                     ? ESP_UI_MUTED : ESP_UI_WHITE;

    LCD_DrawFillRect(110U, 37U, 201U, 18U, ESP_UI_PANEL);
    LCD_WriteString(IP_VALUE_X, IP_VALUE_Y, ip_addr,
                    color, ESP_UI_PANEL, 2U);
}

/**
 * @brief 显示 SSID; 小写转大写, 下划线手画为横线, 最长 28 个字符
 */
static void render_ssid_value(const char *ssid)
{
    size_t i = 0U;
    uint16_t x = SSID_X;
    uint16_t color = ESP_UI_VIOLET;

    LCD_DrawFillRect(137U, 61U, 174U, 10U, ESP_UI_PANEL);

    if (ssid[0] == '\0')
    {
        LCD_WriteString(SSID_X, SSID_Y, "--",
                        ESP_UI_MUTED, ESP_UI_PANEL, 1U);
        return;
    }

    while (ssid[i] != '\0' && i < SSID_MAX_CHARS)
    {
        unsigned char uc = (unsigned char)ssid[i];
        char ch;

        if (uc >= (unsigned char)'a' && uc <= (unsigned char)'z')
        {
            ch = (char)(uc - 32U);
        }
        else if (uc < 32U || uc > 126U)
        {
            ch = '?';
        }
        else
        {
            ch = (char)uc;
        }

        if (ch == '_')
        {
            /* 字库 '_' 码位是箭头图案, 直接在已清开的字段底上画下划线 */
            LCD_DrawHLine((uint16_t)(x + 1U), (uint16_t)(SSID_Y + 7U),
                          4U, color);
        }
        else
        {
            LCD_WriteChar(x, SSID_Y, ch, color, ESP_UI_PANEL, 1U);
        }

        x = (uint16_t)(x + 6U);
        i++;
    }
}

static void render_node(uint8_t index, const char *value, uint16_t color)
{
    static const uint16_t node_x[3] = {11U, 116U, 221U};
    uint16_t x = node_x[index];

    /* 左侧状态条直接覆盖重画; 文本区先填 INNER 再写 */
    LCD_DrawFillRect((uint16_t)(x + 1U), 102U, 2U, 28U, color);
    LCD_DrawFillRect((uint16_t)(x + 5U), 115U, 79U, 12U, ESP_UI_INNER);
    LCD_WriteString((uint16_t)(x + 7U), 117U, value,
                    color, ESP_UI_INNER, 1U);
}

static esp_view_t get_server_view(uint8_t wifi_state, uint8_t server_up)
{
    esp_view_t view;

    if (server_up)
    {
        view.text = "LISTEN";
        view.color = ESP_UI_GREEN;
    }
    else if (wifi_state == ESP_WIFI_CONNECTED)
    {
        view.text = "STARTING";
        view.color = ESP_UI_AMBER;
    }
    else if (wifi_state == ESP_WIFI_CONNECTING)
    {
        view.text = "WAIT";
        view.color = ESP_UI_AMBER;
    }
    else
    {
        view.text = "DOWN";
        view.color = ESP_UI_PINK;
    }

    return view;
}

static void render_channel(int channel, uint8_t wifi_state)
{
    char channel_text[8];
    const char *text = "--";
    uint16_t color = ESP_UI_MUTED;

    if (wifi_state == ESP_WIFI_CONNECTED && channel != ESP_CHANNEL_INVALID)
    {
        /* 两位显示, 如 06 / 11, 与右侧大号数值的视觉重量更接近 */
        snprintf(channel_text, sizeof(channel_text), "%02d", channel);
        text = channel_text;
        color = ESP_UI_VIOLET;
    }

    LCD_DrawFillRect(115U, 156U, 68U, 18U, ESP_UI_PANEL);
    LCD_WriteString(116U, RSSI_Y, text, color, ESP_UI_PANEL, 2U);
}

static void get_rssi_view(int rssi, uint8_t wifi_state,
                          const char **number,
                          const char **quality,
                          uint16_t *color,
                          uint8_t *bars)
{
    static char number_buf[8];

    if (wifi_state != ESP_WIFI_CONNECTED || rssi == ESP_RSSI_INVALID)
    {
        snprintf(number_buf, sizeof(number_buf), "--");
        *number = number_buf;
        *quality = (wifi_state == ESP_WIFI_CONNECTED)
                   ? "MEASURING" : "NO SIGNAL";
        *color = ESP_UI_MUTED;
        *bars = 0U;
        return;
    }

    snprintf(number_buf, sizeof(number_buf), "%d", rssi);
    *number = number_buf;

    if (rssi >= -55)
    {
        *quality = "EXCELLENT";
        *color = ESP_UI_GREEN;
        *bars = 4U;
    }
    else if (rssi >= -66)
    {
        *quality = "GOOD SIGNAL";
        *color = ESP_UI_GREEN;
        *bars = 3U;
    }
    else if (rssi >= -77)
    {
        *quality = "FAIR SIGNAL";
        *color = ESP_UI_AMBER;
        *bars = 2U;
    }
    else
    {
        *quality = "WEAK SIGNAL";
        *color = ESP_UI_PINK;
        *bars = 1U;
    }
}

static void render_rssi(int rssi, uint8_t wifi_state)
{
    static const uint16_t bar_x[4] = {282U, 289U, 296U, 303U};
    static const uint16_t bar_h[4] = {5U, 8U, 11U, 14U};

    const char *number;
    const char *quality;
    uint16_t color;
    uint8_t bars;
    uint8_t i;

    get_rssi_view(rssi, wifi_state, &number, &quality, &color, &bars);

    LCD_DrawFillRect(220U, 156U, 58U, 18U, ESP_UI_PANEL);
    LCD_WriteString(RSSI_X, RSSI_Y, number, color, ESP_UI_PANEL, 2U);

    LCD_DrawFillRect(278U, 157U, 31U, 17U, ESP_UI_PANEL);
    for (i = 0U; i < 4U; i++)
    {
        uint16_t bar_color = (i < bars) ? color : ESP_UI_LINE;
        LCD_DrawFillRect(bar_x[i], (uint16_t)(173U - bar_h[i]),
                         4U, bar_h[i], bar_color);
    }

    LCD_DrawFillRect(220U, 176U, 89U, 10U, ESP_UI_PANEL);
    LCD_WriteString(RSSI_X, RSSI_QUALITY_Y, quality,
                    color, ESP_UI_PANEL, 1U);
}

static esp_view_t get_endpoint_state_view(uint8_t wifi_state,
                                          uint8_t server_up,
                                          int client_id)
{
    esp_view_t view;

    if (client_id >= 0)
    {
        view.text = "READY";
        view.color = ESP_UI_GREEN;
    }
    else if (server_up)
    {
        view.text = "LISTEN";
        view.color = ESP_UI_AMBER;
    }
    else if (wifi_state == ESP_WIFI_CONNECTED)
    {
        view.text = "STARTING";
        view.color = ESP_UI_AMBER;
    }
    else if (wifi_state == ESP_WIFI_CONNECTING)
    {
        view.text = "WAIT";
        view.color = ESP_UI_AMBER;
    }
    else
    {
        view.text = "DOWN";
        view.color = ESP_UI_PINK;
    }

    return view;
}

static void render_endpoint_value(const char *endpoint, uint8_t ip_valid)
{
    uint16_t color = ip_valid ? ESP_UI_WHITE : ESP_UI_MUTED;

    LCD_DrawFillRect(70U, 193U, 174U, 10U, ESP_UI_INNER);
    LCD_WriteString(ENDPOINT_VAL_X, ENDPOINT_VAL_Y, endpoint,
                    color, ESP_UI_INNER, 1U);
}

static void render_endpoint_state(uint8_t wifi_state,
                                  uint8_t server_up,
                                  int client_id)
{
    esp_view_t view = get_endpoint_state_view(wifi_state, server_up, client_id);

    LCD_DrawFillRect(244U, 193U, 61U, 10U, ESP_UI_INNER);
    draw_right_string(ENDPOINT_RIGHT_X, ENDPOINT_VAL_Y,
                      view.text, view.color, ESP_UI_INNER);
}

/* ------------------------------------------------------------------ */
/*  初始化与周期刷新                                                    */
/* ------------------------------------------------------------------ */

void EspUI_Init(void)
{
    last_wifi_state = 0xFFU;
    last_server_up = 0xFFU;
    last_tcp_ready = 0xFFU;
    last_client_id = -99;
    last_channel = ESP_CHANNEL_INVALID;
    last_channel_wifi = 0xFFU;
    last_rssi = ESP_RSSI_INVALID;
    last_rssi_wifi = 0xFFU;
    last_ap_active = 0xFFU;

    last_ip[0] = '\0';
    last_ssid[0] = '\0';
    last_endpoint[0] = '\0';

    LCD_Clear(ESP_UI_BG);

    draw_header_frame();
    draw_hero_frame();
    draw_pipeline_frame();
    draw_footer_frame();

    EspUI_Update();
}

void EspUI_Update(void)
{
    char ip_addr[20];
    char ssid[ESP_SSID_MAX_LEN + 1U];
    char endpoint[32];

    uint8_t wifi_state = ESP_GetWifiState();
    uint8_t server_up = ESP_TcpServerUp();
    uint8_t tcp_ready = ESP_TcpReady();
    int client_id = ESP_TcpClientId();
    int channel = ESP_GetChannel();
    int rssi = ESP_GetRssi();

    /* AP 配网阶段 (STA 尚未联网) 用固定网关/AP 名称覆盖 STA 字段。 */
    uint8_t ap_active = (uint8_t)(ESP_ProvisionActive() &&
                                  wifi_state != ESP_WIFI_CONNECTED);
    uint8_t ap_changed = (ap_active != last_ap_active);
    uint8_t display_state = ap_active ? ESP_WIFI_CONNECTING : wifi_state;
    const char *state_word = ap_active ? "AP SETUP"
                                       : esp_wifi_word(wifi_state);
    uint16_t state_color = ap_active ? ESP_UI_VIOLET
                                     : esp_wifi_color(wifi_state);

    uint8_t wifi_changed = (wifi_state != last_wifi_state);
    uint8_t server_changed = (server_up != last_server_up);
    uint8_t app_changed = (tcp_ready != last_tcp_ready ||
                           client_id != last_client_id);
    uint8_t ip_valid;

    if (ap_active)
    {
        (void)strncpy(ip_addr, ESP_PROV_AP_IPV4, sizeof(ip_addr) - 1U);
        ip_addr[sizeof(ip_addr) - 1U] = '\0';
        (void)strncpy(ssid, ESP_ProvisionGetApSsid(), sizeof(ssid) - 1U);
        ssid[sizeof(ssid) - 1U] = '\0';
        channel = (int)ESP_PROV_AP_CHANNEL;
    }
    else
    {
        ESP_GetIpAddress(ip_addr, sizeof(ip_addr));
        ESP_GetSsid(ssid, sizeof(ssid));
    }

    /* ---- 顶部状态 + Hero 左卡 + 流水线 WIFI 节点 ---- */
    if (wifi_changed || ap_changed)
    {
        render_header_state(state_word, state_color);
        render_hero_state(ap_active ? "AP" : state_word, state_color);
        render_node(0U, ap_active ? "AP" : state_word, state_color);
        render_band_subtitle(ap_active);
    }

    /* ---- IP 与 ENDPOINT 地址 ---- */
    if (strcmp(ip_addr, last_ip) != 0)
    {
        render_ip_value(ip_addr);
        strncpy(last_ip, ip_addr, sizeof(last_ip) - 1U);
        last_ip[sizeof(last_ip) - 1U] = '\0';
    }

    /* ---- SSID ---- */
    if (strcmp(ssid, last_ssid) != 0)
    {
        render_ssid_value(ssid);
        strncpy(last_ssid, ssid, sizeof(last_ssid) - 1U);
        last_ssid[sizeof(last_ssid) - 1U] = '\0';
    }

    /* ---- SERVER 节点 ---- */
    if (wifi_changed || server_changed || ap_changed)
    {
        esp_view_t server_view = get_server_view(display_state, server_up);
        render_node(1U, server_view.text, server_view.color);
    }

    /* ---- APP 节点: link 编号只在这里显示, 避免与中部指标重复 ---- */
    if (app_changed)
    {
        char app_text[16];
        esp_view_t app_view;

        if (client_id >= 0)
        {
            snprintf(app_text, sizeof(app_text), "LINK %d", client_id);
            app_view.text = app_text;
            app_view.color = ESP_UI_BLUE;
        }
        else
        {
            app_view.text = "IDLE";
            app_view.color = ESP_UI_MUTED;
        }

        render_node(2U, app_view.text, app_view.color);
    }

    /* ---- WIFI 信道 ---- */
    if (channel != last_channel ||
        display_state != last_channel_wifi ||
        ap_changed)
    {
        /* AP 信道是本地配置常量, 即使 STA 尚未连接也按“有效”显示。 */
        render_channel(channel,
                       ap_active ? ESP_WIFI_CONNECTED : display_state);
        last_channel = channel;
        last_channel_wifi = display_state;
    }

    /* ---- RSSI: 数值/信号条/质量作为一个小组件整体刷新 ---- */
    if (rssi != last_rssi || display_state != last_rssi_wifi || ap_changed)
    {
        render_rssi(rssi, display_state);
        last_rssi = rssi;
        last_rssi_wifi = display_state;
    }

    /* ---- ENDPOINT 地址串 ---- */
    snprintf(endpoint, sizeof(endpoint), "%s:%u",
             ip_addr, (unsigned)ESP_GetTcpPort());
    if (strcmp(endpoint, last_endpoint) != 0)
    {
        ip_valid = (strcmp(ip_addr, "0.0.0.0") != 0) ? 1U : 0U;
        render_endpoint_value(endpoint, ip_valid);
        strncpy(last_endpoint, endpoint, sizeof(last_endpoint) - 1U);
        last_endpoint[sizeof(last_endpoint) - 1U] = '\0';
    }

    /* ---- ENDPOINT 右侧链路状态 ---- */
    if (wifi_changed || server_changed || app_changed || ap_changed)
    {
        render_endpoint_state(display_state, server_up, client_id);
    }

    /* ---- 快照更新 ---- */
    last_wifi_state = wifi_state;
    last_server_up = server_up;
    last_tcp_ready = tcp_ready;
    last_client_id = client_id;
    last_ap_active = ap_active;
}
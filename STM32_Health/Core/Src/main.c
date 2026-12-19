/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "adc.h"
#include "dma.h"
#include "i2c.h"
#include "rtc.h"
#include "spi.h"
#include "usart.h"
#include "gpio.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "serial.h"
#include "shell.h"
#include <stdio.h>
#include <string.h>

#include "alarm.h"
#include "aht20.h"
#include "max30102.h"        // MAX30102 心率血氧传感器驱动 (I2C1: PB6=SCL / PB7=SDA)
#include "key.h"
#include "st7789v.h"
#include "esp8266.h"
#include "rtc_ui.h"
#include "dash_manager.h"    // 屏幕仪表盘: 时间/温湿度/心率血氧/波形/体温记录

/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

/* USER CODE BEGIN PV */

/* ---- MAX30102 采集参数 (主循环非阻塞采样, 每次只读一帧, 不阻塞 shell/其它任务) ---- */
#define HR_BUF_LEN         200U    /* 单窗采样点数: 50Hz 下 4s, 覆盖 3 个以上脉搏周期 */
#define HR_SAMPLE_MS       10U     /* 采样轮询间隔 (ms): 快于传感器 50Hz (20ms/点), FIFO 才会被取空,
                                      不会积压出旧数据; 读空时驱动返回 HAL_TIMEOUT, 无副作用 */
#define HR_WINDOW_TIMEOUT  6000U   /* 窗口最长等待时间 (ms), 采不满也按已有样本结算, 保证有反馈 */
#define HR_RETRY_MS        5000U   /* 传感器掉线后的重试周期 (ms) */

static uint32_t hr_ir[HR_BUF_LEN];    /* 红外原始样本 */
static uint32_t hr_red[HR_BUF_LEN];   /* 红光原始样本 */

/* ---- 显示页面: 参数页 <-> 时钟页, 由 KEY_A 切换 ---- */
typedef enum {
  UI_PAGE_HEALTH = 0,                 /* 心率 / 血氧参数页 */
  UI_PAGE_CLOCK                       /* RTC 翻页时钟页 */
} UI_Page_t;

static UI_Page_t ui_page = UI_PAGE_HEALTH;

/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */
void HAL_SYSTICK_Callback(void)
{
  // 每1s切换一次LED 运行指示灯
  if(HAL_GetTick() % 1000 == 0)
  {
    HAL_GPIO_TogglePin(GPIOC, GPIO_PIN_13);
  }
}

/* ================= 页面切换 (KEY_A: 参数仪表盘 <-> RTC 时钟) ================= */

#define UI_HINT_X   20

/** @brief 整页绘制时钟页: RTC 翻页时钟 + 底部按键提示 */
static void ClockUI_Draw(void)
{
  RTC_LCD_Init();   /* 清屏并绘制时间 / 日期 / 电量, 后续由 RTC_LCD_Update 翻页刷新 */
  LCD_WriteString(UI_HINT_X, 220, "KEY_A: switch page", ST7789V_GRAY, ST7789V_BLACK, 1);
}

/* ================ ESP8266 <-> 手机 App 双向数据 (TCP) ================ */

#define NET_LINE_BUF_SIZE 160U   /**< 一条下行文本/JSON 命令的最大缓存长度 */

static char     net_line_buf[NET_LINE_BUF_SIZE];
static uint16_t net_line_len = 0U;
static uint8_t  net_line_truncated = 0U;
static uint32_t net_rx_lines = 0U;  /**< 已收到的完整行数 (含 CRLF/LF 分隔) */
static uint32_t net_rx_bytes = 0U;  /**< TCP 下行累计字节数 (含换行符) */

/**
 * @brief  取出 ESP8266 已解析的 TCP 下行字节, 按 LF/CR 拆行并打印到串口。
 * @retval 本次调用是否收到至少一条完整行; 可用于触发立即回帧。
 * @note   网页/App 默认发送一行文本或 JSON 并追加 '\n'; 未带换行的数据会先缓存,
 *         等待后续字节组成完整行。超长行只保留前 NET_LINE_BUF_SIZE-1 字节。
 */
static uint8_t NetRx_Poll(void)
{
  char chunk[64];
  int n;
  int i;
  uint8_t got_line = 0U;

  while ((n = ESP_TcpRead(chunk, sizeof(chunk))) > 0)
  {
    net_rx_bytes += (uint32_t)n;

    for (i = 0; i < n; i++)
    {
      char c = chunk[i];

      if (c == '\r' || c == '\n')
      {
        /* CRLF 的另一半、空行不会重复触发 */
        if (net_line_len > 0U || net_line_truncated)
        {
          net_line_buf[net_line_len] = '\0';
          net_rx_lines++;
          got_line = 1U;

          if (net_line_truncated)
          {
            printf("[NET] RX #%lu (%lu bytes total, line truncated): %s\r\n",
                   (unsigned long)net_rx_lines,
                   (unsigned long)net_rx_bytes,
                   net_line_buf);
          }
          else
          {
            printf("[NET] RX #%lu (%lu bytes total): %s\r\n",
                   (unsigned long)net_rx_lines,
                   (unsigned long)net_rx_bytes,
                   net_line_buf);
          }
        }

        net_line_len = 0U;
        net_line_truncated = 0U;
      }
      else if (!net_line_truncated)
      {
        if ((size_t)(net_line_len + 1U) < sizeof(net_line_buf))
        {
          net_line_buf[net_line_len++] = c;
        }
        else
        {
          net_line_truncated = 1U;
        }
      }
    }
  }

  return got_line;
}

/**
 * @brief 有 App 客户端接入时, 按 ESP_JSON_PERIOD_MS 推送一行 JSON
 * @param now       HAL_GetTick 当前时刻
 * @param immediate 收到下行完整行时置 1, 跳过周期等待立即回一帧完整数据
 *
 * 报文格式与 Android App / DebugWeb 的解析约定一致, 必须以 '\n' 结尾,
 * 接收端按换行符拆分数据流:
 * {"hr":75,"spo2":98,"env_temp":25.1,"humidity":48.2,"valid":1}
 *
 * 收到 App/网页下行行后立即回复的帧额外带 rx_seq/rx_bytes, 便于确认双向链路;
 * Android org.json 与网页解析器会忽略不认识的附加字段。
 */
static void NetUpload_Task(uint32_t now, uint8_t immediate)
{
  static uint32_t last_tx_tick = 0U;
  Dash_SensorData_t *data;
  char json[192];
  int len;
  HAL_StatusTypeDef tx_status;

  if (!ESP_TcpReady())
  {
    return;
  }

  if (!immediate && (now - last_tx_tick) < ESP_JSON_PERIOD_MS)
  {
    return;
  }
  last_tx_tick = now;   /* 发送失败也按 1s 节拍重试, 避免错误时密集重发 */

  data = DashMgr_GetData();
  if (data == NULL)
  {
    return;
  }

  /* valid=0 时 App 不读取 hr/spo2 并显示 "--"; 此时 bpm/spo2 已被清零 */
  if (immediate && net_rx_lines > 0U)
  {
    len = snprintf(json, sizeof(json),
                   "{\"hr\":%.0f,\"spo2\":%.0f,\"env_temp\":%.1f,"
                   "\"humidity\":%.1f,\"valid\":%u,"
                   "\"rx_seq\":%lu,\"rx_bytes\":%lu}\n",
                   (double)data->bpm, (double)data->spo2,
                   (double)data->env_temp, (double)data->humidity,
                   data->sensor_valid ? 1U : 0U,
                   (unsigned long)net_rx_lines,
                   (unsigned long)net_rx_bytes);
  }
  else
  {
    len = snprintf(json, sizeof(json),
                   "{\"hr\":%.0f,\"spo2\":%.0f,\"env_temp\":%.1f,"
                   "\"humidity\":%.1f,\"valid\":%u}\n",
                   (double)data->bpm, (double)data->spo2,
                   (double)data->env_temp, (double)data->humidity,
                   data->sensor_valid ? 1U : 0U);
  }

  if (len <= 0 || (size_t)len >= sizeof(json))
  {
    return;
  }

  tx_status = ESP_TcpSend(json, (uint16_t)len, 2000U);
  if (tx_status != HAL_OK)
  {
    printf("[NET] TCP JSON send failed, status=%d\r\n", (int)tx_status);
  }
}
/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_DMA_Init();
  MX_ADC1_Init();
  MX_I2C1_Init();
  MX_I2C2_Init();
  MX_SPI1_Init();
  MX_USART1_UART_Init();
  MX_USART2_UART_Init();
  MX_RTC_Init();
  /* USER CODE BEGIN 2 */

  /*  整板功能初始化 */
  AHT20_Init();          // 初始化AHT20传感器(环境温湿度传感器)

  ESP_Init();            // 初始化ESP8266: 清零环形缓冲并开启USART2单字节接收中断

  Key_Init();            // 按键初始化 (KEY_A 用于 参数页 <-> 时钟页 切换)
  
  /* MAX30102 心率血氧传感器初始化 (I2C1): 软复位 + 校验 PART_ID, 再配置寄存器并启动采样
     失败不锁死, 主循环里每 5s 重试一次 (总线已自带恢复机制) */
  bool max30102_ok = (MAX30102_Init() == HAL_OK) && (MAX30102_Start() == HAL_OK);
  if (!max30102_ok)
    printf("[MAX] Init failed: check I2C1 wiring (PB6=SCL/PB7=SDA) & power, retry every 5s\r\n");
  else
    printf("[MAX] MAX30102 ready, 200 points (4s) per report\r\n");
  
  LCD_Init();
  LCD_SetRotation(1);
  LCD_Clear(ST7789V_BLACK);

  /* 仪表盘: 顶栏时间/日期/电量, 心率/血氧/体温卡, PPG 波形, 环境温湿度, 体温趋势
     (内部会先采一帧 AHT20/NTC/电池, 再绘制静态框架与首帧数值) */
  DashMgr_Init();

  shell_init();          // shell调试工具初始化
  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */

  uint16_t hr_cnt         = 0U;   /* 当前窗口已采集点数 */
  uint32_t hr_window_tick = 0U;   /* 当前窗口起始时刻 */
  uint32_t hr_last_sample = 0U;   /* 上次采样时刻 */
  uint32_t hr_last_retry  = 0U;   /* 上次重试初始化时刻 */
  uint8_t  hr_err         = 0U;   /* 连续 I2C 失败次数 */
  uint8_t  ui_key_prev    = 0U;   /* 上一轮 KEY_A 的按下状态, 用于取按下沿 */
  bool     hr_contact_prev = false; /* 上一轮的手指接触状态, 用于取接触起始沿 */

  while (1)
  {
    /* Ctrl+C: 立即停止 `max on` 打开的连续打印
       (必须在 shell_task 之前判断, 因为该函数空闲时会把退出标志消费掉) */
    if (SHELL_ABORTED() && MAX30102_IsPrintEnabled())
    {
      MAX30102_SetPrintEnabled(false);
      printf("[MAX] continuous print stopped by Ctrl+C\r\n");
    }

    shell_task();

    /* 解析 AT 命令之外的 ESP8266 异步上报 (WiFi/TCP 连接与断开) */
    ESP_PollEvents();

    /* 自动连接热点、获取 IP 并建立 TCP Server (内部按节拍重试, 非每次循环阻塞) */
    ESP_NetTask();

    /* ================= 按键: 参数仪表盘 <-> RTC 时钟页 ================= */
    Key_Scan();
    uint8_t ui_key_now = Key_IsPressed(KEY_A);
    if (ui_key_now && !ui_key_prev)        /* 只在按下沿切换, 一次按压只翻一页 */
    {
      if (ui_page == UI_PAGE_HEALTH)
      {
        ui_page = UI_PAGE_CLOCK;
        ClockUI_Draw();
      }
      else
      {
        ui_page = UI_PAGE_HEALTH;
        DashMgr_Redraw();                  /* 按缓存数据整页重画, 保留波形/体温趋势 */
      }
    }
    ui_key_prev = ui_key_now;

    /* ================= 页面调度: 只跑当前页面的刷新任务 ================= */
    if (ui_page == UI_PAGE_HEALTH)
      DashMgr_Task();                      /* 仪表盘: 时间/温湿度/体温/电量/波形 */
    else
      RTC_LCD_Update();                    /* 时钟页: 非阻塞翻页动画 */

    uint32_t now = HAL_GetTick();

    /* 读取 App/网页通过 TCP 下发的命令/文本; 收到完整行后立即回一帧 JSON */
    uint8_t rx_line_ready = NetRx_Poll();

    /* App 已连入 ESP8266 TCP Server 时, 按 App 约定的 JSON 行周期推送 */
    NetUpload_Task(now, rx_line_ready);

    /* 接触状态推给仪表盘: 没有手指接触时不显示体温, 接触后要等温度稳定才显示 */
    bool contact_now = max30102_ok && MAX30102_IsContact();
    if (contact_now && !hr_contact_prev)
    {
      /* 手指刚放上: 丢掉之前残留在窗口里的帧, 从第一帧重新计 4s,
         否则这一窗还混着"没手指"的数据, 要再等一整窗才能出结果 (原来约 8s) */
      hr_cnt         = 0U;
      hr_window_tick = now;
    }
    hr_contact_prev = contact_now;
    DashMgr_SetContact(contact_now);

    /* ================= 传感器掉线重试 ================= */
    if (!max30102_ok)
    {
      if ((now - hr_last_retry) >= HR_RETRY_MS)
      {
        hr_last_retry = now;
        max30102_ok = (MAX30102_Init() == HAL_OK) && (MAX30102_Start() == HAL_OK);
        if (MAX30102_IsPrintEnabled())
          printf("[MAX] retry init: %s\r\n", max30102_ok ? "OK" : "FAILED");
        hr_cnt         = 0U;
        hr_err         = 0U;
        hr_window_tick = now;
      }
    }
    else
    {
      /* ================= 采样: 每 20ms 取一帧, 只取不阻塞 ================= */
      if ((now - hr_last_sample) >= HR_SAMPLE_MS)
      {
        hr_last_sample = now;

        uint32_t ir = 0U, red = 0U;
        HAL_StatusTypeDef sr = MAX30102_SampleOnce(&ir, &red);
        if (sr == HAL_OK)
        {
          hr_err = 0U;
          if (hr_cnt == 0U) hr_window_tick = now;   /* 窗口首帧, 记录起点 */
          if (hr_cnt < HR_BUF_LEN)
          {
            hr_ir[hr_cnt]  = ir;
            hr_red[hr_cnt] = red;
            hr_cnt++;
          }
          /* 新样本送入仪表盘波形, 与串口统计窗口互不影响, 波形持续滚动 */
          DashMgr_FeedPpg(ir);
        }
        else if (sr == HAL_ERROR)
        {
          /* FIFO 空是 HAL_TIMEOUT (正常), 只有 HAL_ERROR 才是通信失败 */
          if (++hr_err >= 10U)
          {
            if (MAX30102_IsPrintEnabled())
              printf("[MAX] I2C communication error (%lu total), re-init next cycle\r\n",
                     (unsigned long)MAX30102_I2cErrorCount());
            max30102_ok = false;
            hr_err      = 0U;
          }
        }
      }

      /* ================= 窗口结算: 采满 200 点或超时 ================= */
      /* 超时分支即使一个样本都没采到也会输出诊断, 便于区分"没手指"和"传感器没出数" */
      if ((hr_cnt >= HR_BUF_LEN) || ((now - hr_window_tick) >= HR_WINDOW_TIMEOUT))
      {
        MAX30102_Result_t result = {0};
        (void)MAX30102_Compute(hr_ir, hr_red, hr_cnt, &result);

        /* 串口输出受开关控制: 默认静默, shell 里执行 `max on` 才连续打印 */
        if (MAX30102_IsPrintEnabled())
        {
          if (result.valid)
          {
            printf("[MAX] HR %5.1f BPM | SpO2 ", result.bpm);
            if (result.spo2 > 0.0f) printf("%4.1f %%", result.spo2);
            else                    printf("  n/a");
            if (MAX30102_IsHeld()) printf(" | held");
            printf("\r\n");
          }
          else
          {
            uint16_t peaks = 0U;
            float    amp = 0.0f, dc = 0.0f, pi = 0.0f;
            MAX30102_LastStats(&peaks, &amp);
            MAX30102_LastDc(&dc, &pi);
            if (dc < 2000.0f)
              printf("[MAX] no finger: dc=%.0f samples=%u\r\n", dc, (unsigned)hr_cnt);
            else
              printf("[MAX] weak/artifact: peaks=%u amp=%.0f dc=%.0f PI=%.2f%% samples=%u\r\n",
                     (unsigned)peaks, amp, dc, pi, (unsigned)hr_cnt);
          }
        }

        /* 结果推给仪表盘: 无效时界面显示 "--", 避免残留上一次读数 */
        DashMgr_SetVitals(result.valid ? result.bpm : 0.0f,
                          result.valid ? result.spo2 : 0.0f,
                          result.valid);

        hr_cnt         = 0U;
        hr_window_tick = now;
      }
    }

    /* 当前页面的刷新任务已在上方按 ui_page 分派给 DashMgr_Task() 或 RTC_LCD_Update(). */
  }
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
    
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};
  RCC_PeriphCLKInitTypeDef PeriphClkInit = {0};

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE|RCC_OSCILLATORTYPE_LSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_ON;
  RCC_OscInitStruct.HSEPredivValue = RCC_HSE_PREDIV_DIV1;
  RCC_OscInitStruct.LSEState = RCC_LSE_ON;
  RCC_OscInitStruct.HSIState = RCC_HSI_ON;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLMUL = RCC_PLL_MUL9;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV2;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_2) != HAL_OK)
  {
    Error_Handler();
  }
  PeriphClkInit.PeriphClockSelection = RCC_PERIPHCLK_RTC|RCC_PERIPHCLK_ADC;
  PeriphClkInit.RTCClockSelection = RCC_RTCCLKSOURCE_LSE;
  PeriphClkInit.AdcClockSelection = RCC_ADCPCLK2_DIV6;
  if (HAL_RCCEx_PeriphCLKConfig(&PeriphClkInit) != HAL_OK)
  {
    Error_Handler();
  }
}

/* USER CODE BEGIN 4 */

/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */

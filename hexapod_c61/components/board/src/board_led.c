/**
 * @file    board_led.c
 * @brief   板载 RGB LED（WS2812，GPIO8）：运行心跳指示
 * @note    DevKitC-1 的 LED 为可寻址三色 LED，需通过 RMT 外设发送
 *          WS2812 时序（经 led_strip 组件封装）；
 *          心跳用暗绿色以降低电流并减少刺眼
 */

/* ============================ 头文件 ============================ */
#include "board_led.h"

#include <stdbool.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"

/* ============================ 宏定义 ============================ */

/** LED 数据引脚（DevKitC-1 板载 RGB LED 固定接在 GPIO8） */
#define BOARD_LED_GPIO     GPIO_NUM_8

/** SPI 后端总线：ESP32-C61 无 RMT 外设，WS2812 时序由 SPI MOSI 模拟 */
#define BOARD_LED_SPI_HOST SPI2_HOST

/** 心跳节拍：亮 500ms / 灭 500ms */
#define BOARD_LED_ON_MS    500
#define BOARD_LED_OFF_MS   500

/** 心跳亮度（0~255）：暗绿，避免刺眼也降低功耗 */
#define BOARD_LED_BRIGHT_G 16

/* ============================ 静态变量 ============================ */

static const char *TAG = "board_led";

/** LED 驱动句柄（RMT 后端） */
static led_strip_handle_t s_strip = NULL;

/** 心跳任务是否已创建（保证 board_led_start 幂等） */
static bool s_started = false;

/* ============================ 静态函数 ============================ */

/**
 * @brief  初始化 WS2812 LED（SPI 后端）
 * @note   ESP32-C61 无 RMT 外设，led_strip 用 GPSPI 的 MOSI 线
 *         模拟 WS2812 时序（占用 SPI2，该总线不可再作他用）
 * @return ESP_OK / 错误码
 */
static esp_err_t led_hw_init(void)
{
    /* LED 物理参数：1 颗，GPIO8 */
    led_strip_config_t strip_config = {
        .strip_gpio_num = BOARD_LED_GPIO,
        .max_leds       = 1,
    };
    /* SPI 后端参数：SPI2 + DMA */
    led_strip_spi_config_t spi_config = {
        .clk_src       = SPI_CLK_SRC_DEFAULT,
        .spi_bus       = BOARD_LED_SPI_HOST,
        .flags.with_dma = true,
    };

    esp_err_t ret = led_strip_new_spi_device(&strip_config, &spi_config, &s_strip);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "led strip init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* 先清一次颜色，确保上电初始为灭态 */
    return led_strip_clear(s_strip);
}

/**
 * @brief  心跳任务主体：亮 500ms / 灭 500ms 循环
 */
static void led_heartbeat_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* 亮：暗绿 */
        led_strip_set_pixel(s_strip, 0, 0, BOARD_LED_BRIGHT_G, 0);
        led_strip_refresh(s_strip);
        vTaskDelay(pdMS_TO_TICKS(BOARD_LED_ON_MS));

        /* 灭 */
        led_strip_clear(s_strip);
        vTaskDelay(pdMS_TO_TICKS(BOARD_LED_OFF_MS));
    }
}

/* ============================ 对外接口 ============================ */

esp_err_t board_led_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    esp_err_t ret = led_hw_init();
    if (ret != ESP_OK) {
        return ret;
    }

    /* 心跳任务：栈 2KB，优先级低于业务任务，任意核心调度 */
    BaseType_t ok = xTaskCreate(led_heartbeat_task, "led_hb", 2048,
                                NULL, tskIDLE_PRIORITY + 2, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "heartbeat task create failed");
        return ESP_FAIL;
    }

    s_started = true;
    ESP_LOGI(TAG, "heartbeat started on GPIO%d", BOARD_LED_GPIO);
    return ESP_OK;
}

/**
 * @file    board.c
 * @brief   板级初始化：NVS、默认事件循环
 * @note    仅依赖 ESP-IDF，不依赖任何项目组件
 */
#include "board.h"

#include "esp_log.h"
#include "esp_event.h"
#include "nvs_flash.h"

#include "board_led.h"
#include "board_i2c.h"

static const char *TAG = "board";

esp_err_t board_init(void)
{
    /* 1. NVS 初始化（svc_gait 的 BLE 绑定信息持久化依赖 NVS） */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 2. 默认事件循环（全局唯一，供所有组件使用） */
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* 3. 共享 I2C 总线（C61 仅 1 个 I2C 控制器，OLED/PCA9685 全挂此总线） */
    ESP_ERROR_CHECK(board_i2c_init());

    /* 4. 板载 RGB LED 心跳：500ms 亮/500ms 灭，直观确认固件在跑 */
    ESP_ERROR_CHECK(board_led_start());

    ESP_LOGI(TAG, "board init done");
    return ESP_OK;
}

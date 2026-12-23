/**
 * @file    board_led.h
 * @brief   板载 RGB LED（WS2812，GPIO8）：运行心跳指示
 * @note    DevKitC-1 板上无普通 LED，仅一颗可寻址 RGB LED；
 *          GPIO8 同时是 strapping 引脚，仅在上电采样阶段敏感，
 *          启动后驱动 LED 不影响运行
 */
#ifndef BOARD_LED_H
#define BOARD_LED_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief  启动 LED 心跳任务：500ms 亮（暗绿）/ 500ms 灭交替
 * @note   内部只创建一次任务，重复调用安全（返回 ESP_OK）
 * @return ESP_OK / 错误码
 */
esp_err_t board_led_start(void);

#ifdef __cplusplus
}
#endif

#endif /* BOARD_LED_H */

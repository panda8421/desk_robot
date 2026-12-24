/**
 * @file    board.h
 * @brief   板级抽象：板级初始化（NVS、默认事件循环）与引脚映射
 * @note    仅依赖 ESP-IDF，不依赖任何项目组件
 */
#ifndef BOARD_H
#define BOARD_H

#include "esp_err.h"
#include "driver/gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== 引脚映射（docs/board_c61.md 有完整分配表） ==================== */

/* ---- I2C 共享总线（PCA9685 ×2 + OLED，C61 仅 1 个 I2C 控制器，全部挂此总线） ---- */
#define BOARD_I2C_SDA_GPIO          GPIO_NUM_4
#define BOARD_I2C_SCL_GPIO          GPIO_NUM_5

/* ---- OLED 显示屏（0.96" SSD1315 128x64，SSD1306 兼容，I2C 4 脚模组） ---- */
#define BOARD_OLED_I2C_FREQ_HZ      50000        /* 实测：400k 崩溃、100k 长传输失败、50k 全链路稳定；杜邦线+上拉条件所限 */
#define BOARD_OLED_I2C_ADDR         0x3C         /* 7 位地址（SA0=0，个别模组为 0x3D） */
#define BOARD_OLED_WIDTH            128
#define BOARD_OLED_HEIGHT           64

/* ---- 预留：I2S 音频板 / 电压采样等（后续填充） ---- */

/**
 * @brief  板级初始化：NVS、默认事件循环、共享 I2C 总线、板载 LED 心跳
 * @note   必须最先调用：svc_gait 的 BLE NVS 持久化依赖 NVS 就绪
 * @return ESP_OK / 错误码
 */
esp_err_t board_init(void);

#ifdef __cplusplus
}
#endif

#endif /* BOARD_H */

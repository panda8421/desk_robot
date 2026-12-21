/**
 * @file    board.h
 * @brief   板级抽象：板级初始化（NVS、默认事件循环）
 * @note    仅依赖 ESP-IDF，不依赖任何项目组件；
 *          本板引脚映射待硬件确定后在头文件中补充
 */
#ifndef BOARD_H
#define BOARD_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief  板级初始化：NVS、默认事件循环
 * @note   必须最先调用：svc_gait 的 BLE NVS 持久化依赖 NVS 就绪
 * @return ESP_OK / 错误码
 */
esp_err_t board_init(void);

#ifdef __cplusplus
}
#endif

#endif /* BOARD_H */

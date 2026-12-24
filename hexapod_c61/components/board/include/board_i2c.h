/**
 * @file    board_i2c.h
 * @brief   板级共享 I2C 总线（C61 仅 1 个 I2C 控制器，所有 I2C 器件挂同一总线）
 * @note    仅依赖 ESP-IDF；器件驱动（drv_display 等）通过
 *          board_i2c_bus() 取总线句柄后自行挂载设备
 */
#ifndef BOARD_I2C_H
#define BOARD_I2C_H

#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief  初始化共享 I2C 主机总线（SDA=GPIO4 / SCL=GPIO5，400kHz）
 * @note   内部只初始化一次，重复调用安全（返回 ESP_OK）；
 *         开启内部上拉作为兜底，模组自带上拉时以模组为主
 * @return ESP_OK / 错误码
 */
esp_err_t board_i2c_init(void);

/**
 * @brief  取共享总线句柄（供器件驱动 i2c_master_bus_add_device 挂载）
 * @return 总线句柄；未初始化时返回 NULL
 */
i2c_master_bus_handle_t board_i2c_bus(void);

/**
 * @brief  扫描共享总线上有应答的 7 位地址
 * @param  addrs  输出地址数组
 * @param  max    数组容量
 * @return 实际发现的器件数量
 */
int board_i2c_scan(uint8_t *addrs, int max);

#ifdef __cplusplus
}
#endif

#endif /* BOARD_I2C_H */

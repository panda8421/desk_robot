/**
 * @file    drv_pca9685.h
 * @brief   PCA9685 舵机驱动板（双模块，0x40/0x41，共享 I2C 总线）
 * @note    当前阶段为桌面验证驱动：寄存器读写 + PWM 输出电平测试；
 *          步态侧的 18 路舵机接口待 svc_gait 对接时扩展
 */
#ifndef DRV_PCA9685_H
#define DRV_PCA9685_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 两块驱动板的 7 位 I2C 地址（#2 需焊接 A0 焊盘） */
#define DRV_PCA_ADDR_LEFT   0x40    /* 左侧 3 条腿 */
#define DRV_PCA_ADDR_RIGHT  0x41    /* 右侧 3 条腿 */

/**
 * @brief  初始化：挂载两块 PCA9685 到共享总线（失败自动跳过并告警）
 * @return ESP_OK / 错误码
 */
esp_err_t drv_pca9685_init(void);

void drv_pca9685_register_console_cmds(void);

#ifdef __cplusplus
}
#endif

#endif /* DRV_PCA9685_H */

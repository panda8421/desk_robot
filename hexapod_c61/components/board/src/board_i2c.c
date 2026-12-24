/**
 * @file    board_i2c.c
 * @brief   板级共享 I2C 总线：初始化 + 总线句柄 + 地址扫描
 * @note    C61 仅 1 个 I2C 控制器（SOC_I2C_NUM=1），PCA9685/OLED 等器件
 *          全部挂在同一总线上靠地址区分；
 *          仅依赖 ESP-IDF，控制台命令封装由上层（main）完成
 */

/* ============================ 头文件 ============================ */
#include "board_i2c.h"

#include "esp_log.h"
#include "board.h"

/* ============================ 宏定义 ============================ */

/** 总线探测超时（ms）：共享总线上器件多时单次应答很快，100ms 足够 */
#define BOARD_I2C_TIMEOUT_MS    100

/* ============================ 静态变量 ============================ */

static const char *TAG = "board_i2c";

/** 共享总线句柄（board_i2c_init 后有效） */
static i2c_master_bus_handle_t s_bus = NULL;

/* ============================ 对外接口 ============================ */

esp_err_t board_i2c_init(void)
{
    if (s_bus) {
        return ESP_OK;      /* 幂等 */
    }

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,                  /* C61 唯一的 I2C 控制器 */
        .sda_io_num = BOARD_I2C_SDA_GPIO,
        .scl_io_num = BOARD_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   /* 模组自带上拉，内部上拉兜底 */
    };
    esp_err_t ret = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2c master bus init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "shared i2c bus ready (sda=%d scl=%d)",
             BOARD_I2C_SDA_GPIO, BOARD_I2C_SCL_GPIO);
    return ESP_OK;
}

i2c_master_bus_handle_t board_i2c_bus(void)
{
    return s_bus;
}

int board_i2c_scan(uint8_t *addrs, int max)
{
    if (!s_bus || !addrs || max <= 0) {
        return 0;
    }

    int found = 0;
    /* 扫描全部 7 位地址空间（0x00/0x78+ 为保留段，跳过） */
    for (uint8_t a = 0x08; a < 0x78 && found < max; a++) {
        if (i2c_master_probe(s_bus, a, BOARD_I2C_TIMEOUT_MS) == ESP_OK) {
            addrs[found++] = a;
        }
    }
    return found;
}

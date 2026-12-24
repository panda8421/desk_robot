/**
 * @file    main.c
 * @brief   六足机器人（ESP32-C61）应用层入口：仅做启动编排，不包含业务逻辑
 * @note    初始范围：控制台 + BLE 六足控制（svc_gait）；
 *          WiFi/语音等功能按需在 app_init 中按 板级 -> 服务 -> 控制台命令 顺序追加
 */
#include <stdio.h>

#include "esp_log.h"
#include "esp_chip_info.h"

#include "board.h"
#include "board_i2c.h"
#include "console_cmd.h"
#include "drv_display.h"
#include "drv_pca9685.h"
#include "svc_gait.h"

static const char *TAG = "main";

/**
 * @brief  打印芯片信息（启动时调用一次，便于确认硬件环境）
 */
static void print_chip_info(void)
{
    /* 获取芯片信息：型号、核心数、修订版本等 */
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    /* CONFIG_IDF_TARGET 由构建系统注入，例如 "esp32c61" */
    ESP_LOGI(TAG, "chip: %s, cores=%d, rev=%d",
             CONFIG_IDF_TARGET, chip.cores, chip.revision);
    /* 打印当前可用堆内存，用于早期排查内存不足问题 */
    ESP_LOGI(TAG, "free heap: %u bytes", (unsigned)esp_get_free_heap_size());
}

/**
 * @brief  开机画面：边框 + 双眼（极简脸），上电即有显示内容
 * @note   避免启动后显存为空导致"屏不亮"的误会
 */
static void boot_splash(void)
{
    drv_display_clear();
    drv_display_rect_frame(0, 0, drv_display_width(), drv_display_height(), true);
    drv_display_fill_rect(24, 20, 16, 16, true);    /* 左眼 */
    drv_display_fill_rect(88, 20, 16, 16, true);    /* 右眼 */
    drv_display_flush();
}

/**
 * @brief  控制台命令：i2c scan（扫描共享总线上有应答的 7 位地址）
 * @note   预期器件：0x3C(OLED)、0x40/0x41(PCA9685)；接一件验一件
 */
static int cmd_i2c_scan(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    uint8_t addrs[16];
    int found = board_i2c_scan(addrs, sizeof(addrs));
    if (found == 0) {
        printf("no device answered (sda=%d scl=%d)\n",
               BOARD_I2C_SDA_GPIO, BOARD_I2C_SCL_GPIO);
        return 1;
    }
    printf("%d device(s):", found);
    for (int i = 0; i < found; i++) {
        printf(" 0x%02X", addrs[i]);
    }
    printf("\n");
    return 0;
}

/**
 * @brief  注册所有组件的控制台命令（横切汇总，与启动顺序无关）
 * @note   以后新增组件时只需在此函数追加一行
 */
static void console_cmds_register(void)
{
    const esp_console_cmd_t i2c_scan_cmd = {
        .command = "i2c",
        .help = "Shared I2C bus: i2c scan",
        .func = cmd_i2c_scan,
    };
    console_cmd_add(&i2c_scan_cmd);
    drv_display_register_console_cmds();
    drv_pca9685_register_console_cmds();
    svc_gait_register_console_cmds();
}

/**
 * @brief  应用层启动编排
 * @note   严格按依赖顺序：板级（NVS/事件循环）-> 控制台 -> 服务层
 */
static void app_init(void)
{
    /* 1. Board 层：NVS + 默认事件循环（svc_gait 的 BLE 持久化依赖 NVS） */
    ESP_ERROR_CHECK(board_init());

    /* 2. 控制台（USB-Serial-JTAG REPL，调试通道） */
    ESP_ERROR_CHECK(console_cmd_init());

    /* 3. 服务层：BLE 六足控制（扫描 GoBLE 模块 -> 连接 -> 50ms 周期发包） */
    ESP_ERROR_CHECK(svc_gait_init());
    ESP_ERROR_CHECK(svc_gait_start());

    /* 4. OLED 显示：接在共享 I2C 总线上；任何失败仅告警不阻塞启动
     *    （教训：此处曾用 ESP_ERROR_CHECK，总线异常时导致 panic 重启循环） */
    if (drv_display_init(NULL) == ESP_OK) {
        if (drv_display_start() == ESP_OK) {
            boot_splash();
        } else {
            ESP_LOGW(TAG, "OLED start failed (bus error), display disabled");
        }
    } else {
        ESP_LOGW(TAG, "OLED not detected (skipped), check wiring: "
                      "VCC->3V3 GND->GND SDA->GPIO%d SCL->GPIO%d",
                 BOARD_I2C_SDA_GPIO, BOARD_I2C_SCL_GPIO);
    }

    /* 5. PCA9685 双模块：挂共享总线 + 寄存器读写验证；失败仅告警不阻塞 */
    esp_err_t pca_err = drv_pca9685_init();
    if (pca_err != ESP_OK) {
        ESP_LOGW(TAG, "PCA9685 init failed: %s, servo outputs unavailable",
                 esp_err_to_name(pca_err));
    }

    /* 6. 控制台命令（横切汇总，与启动顺序无关） */
    console_cmds_register();

    ESP_LOGI(TAG, "hexapod_c61 init done");
}

void app_main(void)
{
    print_chip_info();
    app_init();
}

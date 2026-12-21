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
#include "console_cmd.h"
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
 * @brief  注册所有组件的控制台命令（横切汇总，与启动顺序无关）
 * @note   以后新增组件时只需在此函数追加一行
 */
static void console_cmds_register(void)
{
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

    /* 4. 控制台命令（横切汇总，与启动顺序无关） */
    console_cmds_register();

    ESP_LOGI(TAG, "hexapod_c61 init done");
}

void app_main(void)
{
    print_chip_info();
    app_init();
}

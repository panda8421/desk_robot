/**
 * @file    drv_pca9685.c
 * @brief   PCA9685 舵机驱动板桌面验证驱动（双模块 0x40/0x41）
 * @note    验证路径：寄存器读写（MODE1）→ PWM 引擎唤醒 → 输出电平（万用表）；
 *          挂在板级共享 I2C 总线上（board_i2c）
 */
#include "drv_pca9685.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "board.h"
#include "board_i2c.h"
#include "console_cmd.h"

static const char *TAG = "drv_pca9685";

/* ============================ 寄存器定义（数据手册） ============================ */

#define PCA_REG_MODE1       0x00
#define PCA_REG_LED0_ON_L   0x06    /* 每通道 4 字节：ON_L/ON_H/OFF_L/OFF_H */
#define PCA_REG_ALL_LED     0xFA    /* 全通道批量寄存器 */
#define PCA_REG_PRE_SCALE   0xFE

/* MODE1 位定义 */
#define PCA_MODE1_SLEEP     0x10    /* 1=休眠（振荡器停） */
#define PCA_MODE1_AI        0x20    /* 寄存器地址自动递增 */
#define PCA_MODE1_RESTART   0x80

/* LED 满开/满关特殊值：ON[4]=1 满开，OFF[4]=1 满关 */
#define PCA_LED_FULL_ON     0x0010
#define PCA_LED_FULL_OFF    0x1000

/** 目标 PWM 频率 50Hz（舵机标准）对应的预分频值：25M/(4096*50)-1 ≈ 121 */
#define PCA_PRESCALE_50HZ   121

#define PCA_I2C_TIMEOUT_MS  100

/* ============================ 私有状态 ============================ */

typedef struct {
    bool                    inited;         /* 设备已挂载到总线 */
    i2c_master_dev_handle_t dev;
} pca_ctx_t;

static pca_ctx_t s_pca[2];              /* [0]=0x40 左，[1]=0x41 右 */

static const uint8_t s_addr[2] = { DRV_PCA_ADDR_LEFT, DRV_PCA_ADDR_RIGHT };

/* ============================ 底层访问 ============================ */

/* 写寄存器（单字节值） */
static esp_err_t reg_write8(int idx, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_pca[idx].dev, buf, 2, PCA_I2C_TIMEOUT_MS);
}

/* 读寄存器（单字节值）：先写寄存器地址（ReSTART 读），再收 1 字节 */
static esp_err_t reg_read8(int idx, uint8_t reg, uint8_t *val)
{
    esp_err_t err = i2c_master_transmit(s_pca[idx].dev, &reg, 1, PCA_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }
    return i2c_master_receive(s_pca[idx].dev, val, 1, PCA_I2C_TIMEOUT_MS);
}

/* 写某通道的 ON/OFF 计数（寄存器自动递增按 AI 使能与否处理，此处逐字节写，最稳） */
static esp_err_t led_write(int idx, uint8_t ch, uint16_t on, uint16_t off)
{
    if (ch > 15) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err;
    uint8_t base = PCA_REG_LED0_ON_L + 4 * ch;
    const uint8_t vals[4] = {
        (uint8_t)(on & 0xFF), (uint8_t)(on >> 8),
        (uint8_t)(off & 0xFF), (uint8_t)(off >> 8),
    };
    for (int i = 0; i < 4; i++) {
        err = reg_write8(idx, base + i, vals[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

/* 唤醒 PWM 引擎：清 SLEEP -> 设预分频 -> RESTART（预分频仅在 SLEEP 下可写） */
static esp_err_t pwm_wake(int idx)
{
    esp_err_t err;
    uint8_t mode1;

    err = reg_read8(idx, PCA_REG_MODE1, &mode1);
    ESP_RETURN_ON_ERROR(err, TAG, "read mode1 failed");

    /* 1. 进入休眠以允许写预分频 */
    err = reg_write8(idx, PCA_REG_MODE1, (mode1 | PCA_MODE1_SLEEP) & ~PCA_MODE1_RESTART);
    ESP_RETURN_ON_ERROR(err, TAG, "sleep failed");
    vTaskDelay(pdMS_TO_TICKS(1));

    /* 2. 写 50Hz 预分频 */
    err = reg_write8(idx, PCA_REG_PRE_SCALE, PCA_PRESCALE_50HZ);
    ESP_RETURN_ON_ERROR(err, TAG, "prescale failed");

    /* 3. 唤醒 + 地址自动递增 + RESTART */
    err = reg_write8(idx, PCA_REG_MODE1, (mode1 & ~PCA_MODE1_SLEEP) | PCA_MODE1_AI);
    ESP_RETURN_ON_ERROR(err, TAG, "wake failed");
    vTaskDelay(pdMS_TO_TICKS(1));
    err = reg_write8(idx, PCA_REG_MODE1,
                     (uint8_t)((mode1 & ~PCA_MODE1_SLEEP) | PCA_MODE1_AI | PCA_MODE1_RESTART));
    return err;
}

/* ============================ 生命周期 ============================ */

esp_err_t drv_pca9685_init(void)
{
    i2c_master_bus_handle_t bus = board_i2c_bus();
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_STATE, TAG, "i2c bus not ready");

    for (int i = 0; i < 2; i++) {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = s_addr[i],
            .scl_speed_hz = BOARD_OLED_I2C_FREQ_HZ,   /* 与全总线一致，统一由 board.h 配置 */
        };
        esp_err_t err = i2c_master_bus_add_device(bus, &dev_cfg, &s_pca[i].dev);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "add dev 0x%02X failed: %s", s_addr[i], esp_err_to_name(err));
            continue;
        }

        /* 验证寄存器读：MODE1 复位值应为 0x11（SLEEP|ALLCALL） */
        uint8_t mode1 = 0;
        err = reg_read8(i, PCA_REG_MODE1, &mode1);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "0x%02X read MODE1 failed: %s", s_addr[i], esp_err_to_name(err));
            continue;
        }
        if (mode1 != 0x11) {
            ESP_LOGW(TAG, "0x%02X MODE1=0x%02X (expect 0x11)", s_addr[i], mode1);
        }

        /* 验证寄存器写：翻转 AI 位后恢复原值（不动 ALLCALL 等默认配置） */
        uint8_t orig = mode1;
        err = reg_write8(i, PCA_REG_MODE1, orig ^ PCA_MODE1_AI) ||
              reg_read8(i, PCA_REG_MODE1, &mode1) ||
              reg_write8(i, PCA_REG_MODE1, orig);
        if (err != ESP_OK || mode1 != (orig ^ PCA_MODE1_AI)) {
            ESP_LOGE(TAG, "0x%02X r/w test failed", s_addr[i]);
            continue;
        }

        s_pca[i].inited = true;
        /* 唤醒 PWM 引擎到 50Hz：SLEEP 状态下输出不驱动，必须开机即醒 */
        err = pwm_wake(i);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "0x%02X wake failed: %s", s_addr[i], esp_err_to_name(err));
            s_pca[i].inited = false;
            continue;
        }
        ESP_LOGI(TAG, "PCA9685 @0x%02X ready (MODE1 r/w verified, 50Hz)", s_addr[i]);
    }
    return ESP_OK;
}

/* ============================ 控制台命令：pca <info|wake|ch|pin> ============================ */

static int cmd_pca(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: pca <info|wake|ch <addr> <ch> <on> <off>|pin <addr> <ch> <on|off>>\n");
        printf("  addr: 0x40(左) / 0x41(右), ch: 0-15, on/off: 0-4095 tick\n");
        return 1;
    }
    if (strcmp(argv[1], "info") == 0) {
        for (int i = 0; i < 2; i++) {
            uint8_t m = 0, p = 0;
            bool ok = reg_read8(i, PCA_REG_MODE1, &m) == ESP_OK &&
                      reg_read8(i, PCA_REG_PRE_SCALE, &p) == ESP_OK;
            printf("0x%02X: %s", s_addr[i], s_pca[i].inited ? "mounted" : "absent");
            if (ok) {
                printf("  MODE1=0x%02X PRE=%u(%.0fHz)", m, p, 25000000.0 / (4096.0 * (p + 1)));
            }
            printf("\n");
        }
        return 0;
    }
    if (strcmp(argv[1], "wake") == 0) {
        /* 唤醒两块板的 PWM 引擎到 50Hz（相当于套件原代码的 begin+setPWMFreq） */
        for (int i = 0; i < 2; i++) {
            if (s_pca[i].inited) {
                printf("0x%02X wake: %s\n", s_addr[i],
                       esp_err_to_name(pwm_wake(i)));
            }
        }
        return 0;
    }
    if (strcmp(argv[1], "pin") == 0 && argc == 5) {
        /* 输出电平测试：万用表量 PWMx 引脚，fullon=VCC / fulloff=0V */
        int idx = (uint8_t)strtoul(argv[2], NULL, 16) == DRV_PCA_ADDR_RIGHT ? 1 : 0;
        int ch = atoi(argv[3]);
        uint16_t val = (strcmp(argv[4], "on") == 0) ? PCA_LED_FULL_ON : PCA_LED_FULL_OFF;
        esp_err_t err = led_write(idx, ch, val, (val == PCA_LED_FULL_ON) ? 0 : PCA_LED_FULL_OFF);
        printf("0x%02X ch%d %s: %s\n", s_addr[idx], ch,
               (val == PCA_LED_FULL_ON) ? "full-on" : "full-off", esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "ch") == 0 && argc == 6) {
        /* 常规 PWM：pca ch 40 0 0 2048 -> 50% 占空比（先 wake） */
        int idx = (uint8_t)strtoul(argv[2], NULL, 16) == DRV_PCA_ADDR_RIGHT ? 1 : 0;
        int ch = atoi(argv[3]);
        uint16_t on = (uint16_t)atoi(argv[4]);
        uint16_t off = (uint16_t)atoi(argv[5]);
        esp_err_t err = led_write(idx, ch, on, off);
        printf("0x%02X ch%d on=%u off=%u: %s\n", s_addr[idx], ch, on, off, esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    printf("unknown sub-command\n");
    return 1;
}

/* ============================ 舵机接口 ============================ */

/* 舵机脉冲参数：500~2500µs 对应 0~180°（MG90S 标准） */
#define SERVO_PULSE_MIN_US      500
#define SERVO_PULSE_MAX_US      2500
#define SERVO_ANGLE_MAX_DEG     180
#define SERVO_PULSE_RANGE_US    (SERVO_PULSE_MAX_US - SERVO_PULSE_MIN_US)

/* 角度 -> PCA9685 tick（4096 tick = 20ms 周期，即 1 tick ≈ 4.88µs） */
static uint16_t servo_angle_to_ticks(float angle)
{
    if (angle < 0.0f) {
        angle = 0.0f;
    }
    if (angle > SERVO_ANGLE_MAX_DEG) {
        angle = SERVO_ANGLE_MAX_DEG;
    }
    float pulse_us = SERVO_PULSE_MIN_US + angle / SERVO_ANGLE_MAX_DEG * SERVO_PULSE_RANGE_US;
    uint32_t ticks = (uint32_t)(pulse_us * 4096.0f / 20000.0f + 0.5f);
    return (uint16_t)ticks;
}

/* 设某通道舵机角度 */
static esp_err_t servo_set_angle(int idx, uint8_t ch, float angle)
{
    esp_err_t err = pwm_wake(idx);      /* 确保 50Hz 引擎在跑（幂等） */
    if (err != ESP_OK) {
        return err;
    }
    return led_write(idx, ch, 0, servo_angle_to_ticks(angle));
}

/* ============================ 控制台命令：servo ============================ */

/* 行程扫描：0°->90°->180°->90°->0°，验证舵机行程与方向 */
static esp_err_t servo_sweep(int idx, uint8_t ch)
{
    static const float path[] = { 0, 90, 180, 90, 0 };
    esp_err_t err = ESP_OK;
    for (int i = 0; i < (int)(sizeof(path) / sizeof(path[0])) && err == ESP_OK; i++) {
        printf("  angle=%.0f\n", path[i]);
        err = servo_set_angle(idx, ch, path[i]);
        vTaskDelay(pdMS_TO_TICKS(800));     /* 舵机走到位需要时间 */
    }
    return err;
}

static int cmd_servo(int argc, char **argv)
{
    if (argc < 4) {
        printf("usage: servo <0x40|0x41> <ch 0-15> <angle 0-180|sweep>\n");
        printf("  例: servo 40 0 90    -> 0x40 板 ch0 转到 90°\n");
        printf("      servo 41 3 sweep -> 0x41 板 ch3 行程扫描\n");
        return 1;
    }
    int idx = (uint8_t)strtoul(argv[1], NULL, 16) == DRV_PCA_ADDR_RIGHT ? 1 : 0;
    int ch = atoi(argv[2]);
    if (!s_pca[idx].inited) {
        printf("PCA9685 0x%02X not mounted\n", s_addr[idx]);
        return 1;
    }
    if (strcmp(argv[3], "sweep") == 0) {
        printf("sweep 0x%02X ch%d...\n", s_addr[idx], ch);
        esp_err_t err = servo_sweep(idx, ch);
        printf("sweep done: %s\n", esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    float angle = (float)atof(argv[3]);
    esp_err_t err = servo_set_angle(idx, ch, angle);
    printf("0x%02X ch%d -> %.0f deg: %s\n", s_addr[idx], ch, angle, esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

void drv_pca9685_register_console_cmds(void)
{
    const esp_console_cmd_t cmds[] = {
        { .command = "pca",    .help = "PCA9685: pca <info|wake|ch|pin ...>", .func = cmd_pca },
        { .command = "servo",  .help = "Servo: servo <addr> <ch> <angle|sweep>", .func = cmd_servo },
    };
    for (int i = 0; i < (int)(sizeof(cmds) / sizeof(cmds[0])); i++) {
        if (console_cmd_add(&cmds[i]) != ESP_OK) {
            ESP_LOGW(TAG, "register '%s' cmd failed", cmds[i].command);
        }
    }
}

/**
 * @file    svc_gait.c
 * @brief   步态服务实现：ESP32 作为 BLE Central 扮演手机 APP，经蓝牙模块驱动六足 ATmega328P
 *
 * ## 协议说明（逆向自 AR6 资料包 GoBLE.cpp / AR6-PS2control-code.ino / ble.ino）
 *
 * 六足控制板上插着 BLE 透传模块（GoBLE 生态，配置见资料包 08APP/ble.ino）：
 *   服务 UUID 0xDFB0，写特征值 0xDFB1，模块<->ATmega 串口 115200。
 * 手机 huaBLE/GoBLE APP 经该模块透传 GoBLE 包控制 ATmega；本组件让 ESP32
 * 作为 BLE Central 连接同一模块，向 0xDFB1 特征值写入相同格式的包，
 * 效果与手机 APP 完全一致，ATmega 固件与接线均无需改动。
 *
 * GoBLE 包格式（长度 10+N 字节）：
 *   [0]=0x55  [1]=0xAA  [2]=0x11
 *   [3]=N 按下按钮数(0~5)
 *   [4]=摇杆状态占位(固定 0)
 *   [5..5+N-1]=按下按钮 ID（1上 2右 3下 4左 5SELECT 6START）
 *   [5+N..8+N]=摇杆数据（仅前 2 字节有效：X、Y，0~255，中值 127）
 *   [9+N]=校验和（前序所有字节之和的低 8 位）
 *
 * ATmega 侧指令映射（receiveDataHandler）：
 *   X>190 前进 / X<80 后退 / Y>190 右转 / Y<80 左转 / 其余站定
 *   按钮1~4 切换步态子模式 / 按钮5 进走路模式 / 按钮6 进跳舞模式
 *   开机默认 MODE_WALK，直接发摇杆包即可行走。
 *
 * ## 连接策略
 *
 * 启动后自动扫描：默认按广播中携带的 16 位服务 UUID 0xDFB0 匹配模块；
 * 若 CONFIG_SVC_GAIT_BLE_NAME 非空则改用广播名匹配。连接后做服务发现，
 * 拿到 0xDFB1 特征值句柄即可写入。断线自动回到扫描状态重连。
 * 包长最大 11 字节，默认 ATT MTU(23) 足够，无需 MTU 交换。
 *
 * 安全机制（原厂固件自带）：1s 无有效包自动站定，15s 重置连接。
 * 因此本组件以 20Hz 周期持续发包，空闲发"停止"包维持链路。
 */
#include "svc_gait.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_check.h"
#include "esp_console.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "console_cmd.h"

/* NimBLE */
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "services/gap/ble_svc_gap.h"

static const char *TAG = "svc_gait";

/* ---- 协议常量 ---- */
#define GOBLE_HEADER1        0x55
#define GOBLE_HEADER2        0xAA
#define GOBLE_ADDRESS        0x11
#define GOBLE_JOY_PLACEHOLDER 0        /* [4] 占位字节 */
#define GOBLE_BASE_LEN       10        /* N=0 时的包长 */
#define GOBLE_BTN_SUBMODE_1  1         /* APP 上键 -> 子模式1 */
#define GOBLE_BTN_SUBMODE_2  3         /* APP 下键 -> 子模式2 */
#define GOBLE_BTN_SUBMODE_3  4         /* APP 左键 -> 子模式3 */
#define GOBLE_BTN_SUBMODE_4  2         /* APP 右键 -> 子模式4 */
#define GOBLE_BTN_SELECT     5         /* 进走路模式 */
#define GOBLE_BTN_START      6         /* 进跳舞模式 */
#define BTN_INJECT_CYCLES    3         /* 按键注入持续的发包周期数 */

/* 摇杆阈值（与 ATmega 侧 190/80 保持一致，取值走极端确保跨过阈值） */
#define JOY_MID   127
#define JOY_HIGH  255
#define JOY_LOW   0

/* ---- GoBLE 服务/特征值（模块 AT 配置，见 ble.ino） ---- */
static const ble_uuid16_t UUID_SVC_GOBLE = BLE_UUID16_INIT(0xFFE0);
static const ble_uuid16_t UUID_CHR_GOBLE = BLE_UUID16_INIT(0xFFE1);

/* ---- 连接参数：30~45ms 连接间隔，兼顾指令延迟与共存带宽 ---- */
static const struct ble_gap_conn_params s_conn_params = {
    .scan_itvl        = 0x30,
    .scan_window      = 0x30,
    .itvl_min         = 24,        /* 30ms（单位 1.25ms） */
    .itvl_max         = 36,        /* 45ms */
    .latency          = 0,
    .supervision_timeout = 400,    /* 4s（单位 10ms） */
    .min_ce_len       = 0,
    .max_ce_len       = 0,
};

/* ---- 私有状态 ---- */
typedef struct {
    bool             initialized;
    bool             running;
    /* BLE 链路状态 */
    volatile bool    ble_ready;            /* 0xDFB1 特征值发现完成，可写入 */
    volatile bool    scanning;
    volatile int16_t conn_handle;          /* -1 = 未连接 */
    uint16_t         val_handle;           /* 0xDFB1 特征值句柄 */
    ble_addr_t       peer_addr;            /* 对端模块地址（日志用） */
    /* 业务状态 */
    volatile uint8_t motion;               /* svc_gait_motion_t */
    volatile uint8_t btn_id;               /* 注入中的按钮 ID（0=无） */
    volatile uint8_t btn_cycles_left;      /* 剩余注入周期数 */
} svc_gait_ctx_t;

static svc_gait_ctx_t s_ctx;

/* ---- 前向声明（GAP/服务/特征值回调互相引用） ---- */
static int gait_gap_event(struct ble_gap_event *event, void *arg);
static int gait_disc_svc_cb(uint16_t conn_handle,
                            const struct ble_gatt_error *error,
                            const struct ble_gatt_svc *service, void *arg);
static int gait_disc_chr_cb(uint16_t conn_handle,
                            const struct ble_gatt_error *error,
                            const struct ble_gatt_chr *chr, void *arg);
static uint16_t s_dump_wr_handle;           /* 兜底：首个可写特征值句柄 */
static uint16_t s_goble_start;
static uint16_t s_goble_end;

/* ---- GoBLE 组包 ---- */

/**
 * @brief  构造一帧 GoBLE 包
 * @param  buf       输出缓冲（至少 GOBLE_BASE_LEN+1 字节）
 * @param  joy_x     摇杆 X (0~255)
 * @param  joy_y     摇杆 Y (0~255)
 * @param  btn_id    注入按钮 ID（0 表示无按键）
 * @return 包总长度
 */
static size_t build_packet(uint8_t *buf, uint8_t joy_x, uint8_t joy_y, uint8_t btn_id)
{
    size_t i = 0;
    buf[i++] = GOBLE_HEADER1;
    buf[i++] = GOBLE_HEADER2;
    buf[i++] = GOBLE_ADDRESS;
    buf[i++] = (btn_id > 0) ? 1 : 0;        /* N：同时最多注入一个按钮 */
    buf[i++] = GOBLE_JOY_PLACEHOLDER;
    if (btn_id > 0) {
        buf[i++] = btn_id;
    }
    buf[i++] = joy_x;
    buf[i++] = joy_y;
    buf[i++] = 0;                            /* 摇杆扩展字节，无效 */
    buf[i++] = 0;                            /* 摇杆扩展字节，无效 */
    /* 校验和：前序字节之和（8 位自然溢出） */
    uint8_t sum = 0;
    for (size_t k = 0; k < i; k++) {
        sum += buf[k];
    }
    buf[i++] = sum;
    return i;
}

/* 摇杆值 -> 运动映射 */
static void motion_to_joystick(uint8_t motion, uint8_t *x, uint8_t *y)
{
    switch (motion) {
    case SVC_GAIT_MOTION_FORWARD:    *x = JOY_HIGH; *y = JOY_MID;  break;
    case SVC_GAIT_MOTION_BACKWARD:   *x = JOY_LOW;  *y = JOY_MID;  break;
    case SVC_GAIT_MOTION_TURN_RIGHT: *x = JOY_MID;  *y = JOY_HIGH; break;
    case SVC_GAIT_MOTION_TURN_LEFT:  *x = JOY_MID;  *y = JOY_LOW;  break;
    case SVC_GAIT_MOTION_STOP:
    default:                         *x = JOY_MID;  *y = JOY_MID;  break;
    }
}

/* ---- BLE：写入一帧 ---- */
static void gait_ble_send(const uint8_t *pkt, size_t len)
{
    int rc = ble_gattc_write_no_rsp_flat(s_ctx.conn_handle, s_ctx.val_handle,
                                         pkt, (uint16_t)len);
    if (rc != 0) {
        /* 写失败大概率是刚好掉线，等 GAP 事件触发重连 */
        ESP_LOGD(TAG, "write rc=%d", rc);
    }
}

/* ---- BLE：扫描启动 ---- */
static void gait_ble_start_scan(void)
{
    if (s_ctx.scanning || s_ctx.conn_handle >= 0) {
        return;
    }
    uint8_t own_addr_type;
    ble_hs_id_infer_auto(0, &own_addr_type);

    struct ble_gap_disc_params disc_params = {
        .itvl                     = 0x60,   /* 60ms */
        .window                   = 0x30,   /* 30ms，占空 50% */
        .filter_policy            = 0,
        .limited                  = 0,
        .passive                  = 0,      /* 主动扫描，取广播名 */
        .filter_duplicates        = 1,
    };
    int rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &disc_params,
                          gait_gap_event, NULL);
    if (rc == 0) {
        s_ctx.scanning = true;
        ESP_LOGI(TAG, "ble scanning for GoBLE module...");
    } else {
        ESP_LOGW(TAG, "scan start rc=%d", rc);
    }
}

/* ---- BLE：广播解析与设备匹配 ---- */
static bool adv_match(const struct ble_gap_disc_desc *desc)
{
    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, desc->data, desc->length_data) != 0) {
        return false;
    }

    /* 广播名（默认 DEBUG 级别避免刷屏；需要看周围设备时调高日志级别） */
    if (fields.name_len > 0) {
        char name[32] = {0};
        size_t n = (fields.name_len < sizeof(name) - 1) ? fields.name_len : sizeof(name) - 1;
        memcpy(name, fields.name, n);
        ESP_LOGD(TAG, "adv: name=\"%s\" rssi=%d", name, desc->rssi);
        const char *want = CONFIG_SVC_GAIT_BLE_NAME;
        if (want[0] != '\0') {
            return (strcmp(name, want) == 0);
        }
    }

    /* 未配置名字：按广播中的 GoBLE 服务 UUID 0xDFB0 匹配 */
    if (fields.num_uuids16 > 0) {
        for (int i = 0; i < fields.num_uuids16; i++) {
            if (ble_uuid_cmp(&fields.uuids16[i].u, &UUID_SVC_GOBLE.u) == 0) {
                return true;
            }
        }
    }
    return false;
}

/* ---- BLE：GAP 事件（扫描 + 连接状态） ---- */
static int gait_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {

    case BLE_GAP_EVENT_DISC:
        if (adv_match(&event->disc)) {
            s_ctx.peer_addr = event->disc.addr;
            ESP_LOGI(TAG, "GoBLE module found, connecting...");
            ble_gap_disc_cancel();
            s_ctx.scanning = false;
            ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &event->disc.addr,
                            30000, &s_conn_params, gait_gap_event, NULL);
        }
        return 0;

    case BLE_GAP_EVENT_CONNECT:
        s_ctx.scanning = false;
        if (event->connect.status == 0) {
            s_ctx.conn_handle = event->connect.conn_handle;
            s_ctx.ble_ready = false;
            s_dump_wr_handle = 0;
            s_goble_start = 0;
            s_goble_end = 0;
            ESP_LOGI(TAG, "connected, discovering services...");
            ble_gattc_disc_all_svcs(s_ctx.conn_handle, gait_disc_svc_cb, NULL);
        } else {
            ESP_LOGW(TAG, "connect failed rc=%d, rescan", event->connect.status);
            s_ctx.conn_handle = -1;
            gait_ble_start_scan();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        if (s_ctx.conn_handle == event->disconnect.conn.conn_handle) {
            ESP_LOGW(TAG, "disconnected (reason=0x%02x), rescan",
                     event->disconnect.reason);
            s_ctx.conn_handle = -1;
            s_ctx.ble_ready = false;
            s_ctx.val_handle = 0;
        }
        gait_ble_start_scan();
        return 0;

    default:
        return 0;
    }
}

/* ---- BLE：GATT 发现（串行：先枚举服务，再枚举特征值） ---- */

static int gait_disc_chr_cb(uint16_t conn_handle,
                            const struct ble_gatt_error *error,
                            const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    char uuid[BLE_UUID_STR_LEN];

    /* EDONE / chr==NULL 表示发现流程正常结束，不是错误 */
    if (error->status == BLE_HS_EDONE || chr == NULL) {
        if (s_ctx.ble_ready) {
            ESP_LOGI(TAG, "discovery done, val_handle=%u", s_ctx.val_handle);
            return 0;
        }
        if (s_dump_wr_handle != 0) {
            s_ctx.val_handle = s_dump_wr_handle;
            s_ctx.ble_ready = true;
            ESP_LOGI(TAG, "fallback link ready! first writable chr, val_handle=%u",
                     s_dump_wr_handle);
            return 0;
        }
        ESP_LOGW(TAG, "no writable characteristic, reconnect");
        ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    if (error->status != 0) {
        ESP_LOGW(TAG, "chr discovery failed rc=%d", error->status);
        return 0;
    }

    ble_uuid_to_str(&chr->uuid.u, uuid);
    ESP_LOGI(TAG, "chr: %s val_handle=%u props=0x%02X",
             uuid, chr->val_handle, chr->properties);

    if (ble_uuid_cmp(&chr->uuid.u, &UUID_CHR_GOBLE.u) == 0) {
        s_ctx.val_handle = chr->val_handle;
        s_ctx.ble_ready = true;
        ESP_LOGI(TAG, "GoBLE link ready! peer=%02X:%02X:%02X:%02X:%02X:%02X val_handle=%u",
                 s_ctx.peer_addr.val[5], s_ctx.peer_addr.val[4], s_ctx.peer_addr.val[3],
                 s_ctx.peer_addr.val[2], s_ctx.peer_addr.val[1], s_ctx.peer_addr.val[0],
                 s_ctx.val_handle);
    } else if (s_dump_wr_handle == 0 &&
               (chr->properties & (BLE_GATT_CHR_PROP_WRITE | BLE_GATT_CHR_PROP_WRITE_NO_RSP))) {
        s_dump_wr_handle = chr->val_handle;     /* 兜底候选 */
    }
    return 0;
}

static int gait_disc_svc_cb(uint16_t conn_handle,
                            const struct ble_gatt_error *error,
                            const struct ble_gatt_svc *service, void *arg)
{
    (void)arg;
    char uuid[BLE_UUID_STR_LEN];

    if (error->status == BLE_HS_EDONE || service == NULL) {
        /* 服务枚举结束：优先只扫目标服务区间，没找到就扫全表 */
        if (s_goble_end != 0) {
            ESP_LOGI(TAG, "svc 0x%04X found, discovering chars 0x%04X-0x%04X",
                     (unsigned)UUID_SVC_GOBLE.value, s_goble_start, s_goble_end);
            ble_gattc_disc_all_chrs(conn_handle, s_goble_start, s_goble_end,
                                    gait_disc_chr_cb, NULL);
        } else {
            ESP_LOGW(TAG, "svc 0x%04X not found, scanning full GATT table",
                     (unsigned)UUID_SVC_GOBLE.value);
            ble_gattc_disc_all_chrs(conn_handle, 1, 0xffff, gait_disc_chr_cb, NULL);
        }
        return 0;
    }
    if (error->status != 0) {
        ESP_LOGW(TAG, "svc discovery failed rc=%d", error->status);
        return 0;
    }

    ble_uuid_to_str(&service->uuid.u, uuid);
    ESP_LOGI(TAG, "svc: %s handles=0x%04X-0x%04X",
             uuid, service->start_handle, service->end_handle);

    if (ble_uuid_cmp(&service->uuid.u, &UUID_SVC_GOBLE.u) == 0) {
        s_goble_start = service->start_handle;
        s_goble_end = service->end_handle;
    }
    return 0;
}

/* ---- BLE：协议栈回调 ---- */
static void gait_on_stack_sync(void)
{
    /* 协议栈就绪，开始扫描 */
    gait_ble_start_scan();
}

static void gait_on_stack_reset(int reason)
{
    ESP_LOGW(TAG, "host reset, reason=%d", reason);
}

static void gait_host_task(void *param)
{
    nimble_port_run();                  /* 返回即协议栈退出 */
    nimble_port_freertos_deinit();
}

/* ---- 周期发送任务 ---- */
static void svc_gait_task(void *arg)
{
    (void)arg;
    const TickType_t period = pdMS_TO_TICKS(CONFIG_SVC_GAIT_PERIOD_MS);
    uint8_t pkt[GOBLE_BASE_LEN + 1];

    while (s_ctx.running) {
        if (s_ctx.ble_ready) {
            uint8_t x, y;
            uint8_t btn = 0;

            /* 按键注入优先（切子模式/模式切换），持续若干周期后自动释放 */
            if (s_ctx.btn_cycles_left > 0) {
                btn = s_ctx.btn_id;
                s_ctx.btn_cycles_left--;
            }

            motion_to_joystick(s_ctx.motion, &x, &y);
            size_t len = build_packet(pkt, x, y, btn);
            gait_ble_send(pkt, len);
        }
        /* 未连接时不发包；ATmega 1s 收不到包自动站定（安全兜底） */
        vTaskDelay(period);
    }
    vTaskDelete(NULL);
}

/* ---- 生命周期 ---- */
esp_err_t svc_gait_init(void)
{
    if (s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    s_ctx.motion = SVC_GAIT_MOTION_STOP;
    s_ctx.conn_handle = -1;
    s_ctx.val_handle = 0;

    /* NimBLE 初始化（Controller + Host） */
    ESP_RETURN_ON_ERROR(nimble_port_init(), TAG, "nimble_port_init failed");
    /* 周期性透传会让 NimBLE 的 INFO 日志刷屏，压到 WARN */
    esp_log_level_set("NimBLE", ESP_LOG_WARN);
    ble_hs_cfg.sync_cb  = gait_on_stack_sync;
    ble_hs_cfg.reset_cb = gait_on_stack_reset;
    ble_svc_gap_device_name_set("desk-robot");
    nimble_port_freertos_init(gait_host_task);

    s_ctx.initialized = true;
    ESP_LOGI(TAG, "init done (ble central, svc=0xDFB0 chr=0xDFB1)");
    return ESP_OK;
}

esp_err_t svc_gait_start(void)
{
    ESP_RETURN_ON_FALSE(s_ctx.initialized, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    if (s_ctx.running) {
        return ESP_ERR_INVALID_STATE;
    }
    s_ctx.running = true;
    BaseType_t ret = xTaskCreate(svc_gait_task, "svc_gait",
                                 CONFIG_SVC_GAIT_TASK_STACK_SIZE, NULL,
                                 CONFIG_SVC_GAIT_TASK_PRIORITY, NULL);
    return (ret == pdPASS) ? ESP_OK : ESP_FAIL;
}

esp_err_t svc_gait_stop(void)
{
    s_ctx.running = false;
    /* 停止后 ATmega 1s 内自动站定（原厂安全兜底） */
    return ESP_OK;
}

esp_err_t svc_gait_deinit(void)
{
    s_ctx.initialized = false;
    s_ctx.running = false;
    if (s_ctx.conn_handle >= 0) {
        ble_gap_terminate(s_ctx.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    return ESP_OK;
}

/* ---- 业务 API ---- */
bool svc_gait_ble_ready(void)
{
    return s_ctx.initialized && s_ctx.ble_ready;
}

esp_err_t svc_gait_set_motion(svc_gait_motion_t motion)
{
    ESP_RETURN_ON_FALSE(s_ctx.initialized, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(motion <= SVC_GAIT_MOTION_TURN_RIGHT,
                        ESP_ERR_INVALID_ARG, TAG, "invalid motion %d", motion);
    s_ctx.motion = (uint8_t)motion;
    return ESP_OK;
}

esp_err_t svc_gait_get_motion(svc_gait_motion_t *motion)
{
    ESP_RETURN_ON_FALSE(motion != NULL, ESP_ERR_INVALID_ARG, TAG, "null ptr");
    ESP_RETURN_ON_FALSE(s_ctx.initialized, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    *motion = (svc_gait_motion_t)s_ctx.motion;
    return ESP_OK;
}

esp_err_t svc_gait_set_submode(uint8_t submode)
{
    ESP_RETURN_ON_FALSE(s_ctx.initialized, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    ESP_RETURN_ON_FALSE(submode >= 1 && submode <= 4,
                        ESP_ERR_INVALID_ARG, TAG, "submode %d out of 1~4", submode);
    static const uint8_t btn_map[5] = {
        0, GOBLE_BTN_SUBMODE_1, GOBLE_BTN_SUBMODE_2, GOBLE_BTN_SUBMODE_3, GOBLE_BTN_SUBMODE_4
    };
    s_ctx.btn_id = btn_map[submode];
    s_ctx.btn_cycles_left = BTN_INJECT_CYCLES;
    return ESP_OK;
}

esp_err_t svc_gait_enter_walk(void)
{
    ESP_RETURN_ON_FALSE(s_ctx.initialized, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    s_ctx.btn_id = GOBLE_BTN_SELECT;
    s_ctx.btn_cycles_left = BTN_INJECT_CYCLES;
    s_ctx.motion = SVC_GAIT_MOTION_STOP;
    return ESP_OK;
}

esp_err_t svc_gait_enter_dance(void)
{
    ESP_RETURN_ON_FALSE(s_ctx.initialized, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    s_ctx.btn_id = GOBLE_BTN_START;
    s_ctx.btn_cycles_left = BTN_INJECT_CYCLES;
    s_ctx.motion = SVC_GAIT_MOTION_STOP;
    return ESP_OK;
}

/* ---- 控制台命令 ---- */

static const char *motion_name(uint8_t motion)
{
    switch (motion) {
    case SVC_GAIT_MOTION_FORWARD:    return "forward";
    case SVC_GAIT_MOTION_BACKWARD:   return "backward";
    case SVC_GAIT_MOTION_TURN_LEFT:  return "turn_left";
    case SVC_GAIT_MOTION_TURN_RIGHT: return "turn_right";
    case SVC_GAIT_MOTION_STOP:       return "stop";
    default:                         return "?";
    }
}

/* 用法：gait fwd|back|left|right|stop|walk|dance|sub|send|status|ble
 *       gait sub <1-4>    切步态子模式
 *       gait send <x> <y> 发原始摇杆值（0~255，调试协议用）
 *       gait ble          显示 BLE 链路状态 */
static void print_usage(void)
{
    printf("usage:\n"
           "  gait fwd|back|left|right|stop\n"
           "  gait walk|dance          switch ATmega mode\n"
           "  gait sub <1-4>           set gait submode\n"
           "  gait send <x> <y>        raw joystick values (0-255)\n"
           "  gait status              show current motion\n"
           "  gait ble                 show BLE link state\n");
}

static int cmd_gait(int argc, char **argv)
{
    if (argc < 2) {
        print_usage();
        return 1;
    }

    if (strcmp(argv[1], "fwd") == 0) {
        ESP_ERROR_CHECK(svc_gait_set_motion(SVC_GAIT_MOTION_FORWARD));
        printf("ok, forward\n");
        return 0;
    }
    if (strcmp(argv[1], "back") == 0) {
        ESP_ERROR_CHECK(svc_gait_set_motion(SVC_GAIT_MOTION_BACKWARD));
        printf("ok, backward\n");
        return 0;
    }
    if (strcmp(argv[1], "left") == 0) {
        ESP_ERROR_CHECK(svc_gait_set_motion(SVC_GAIT_MOTION_TURN_LEFT));
        printf("ok, turn left\n");
        return 0;
    }
    if (strcmp(argv[1], "right") == 0) {
        ESP_ERROR_CHECK(svc_gait_set_motion(SVC_GAIT_MOTION_TURN_RIGHT));
        printf("ok, turn right\n");
        return 0;
    }
    if (strcmp(argv[1], "stop") == 0) {
        ESP_ERROR_CHECK(svc_gait_set_motion(SVC_GAIT_MOTION_STOP));
        printf("ok, stop\n");
        return 0;
    }
    if (strcmp(argv[1], "walk") == 0) {
        ESP_ERROR_CHECK(svc_gait_enter_walk());
        printf("ok, enter walk mode\n");
        return 0;
    }
    if (strcmp(argv[1], "dance") == 0) {
        ESP_ERROR_CHECK(svc_gait_enter_dance());
        printf("ok, enter dance mode\n");
        return 0;
    }
    if (strcmp(argv[1], "sub") == 0) {
        if (argc != 3) {
            print_usage();
            return 1;
        }
        int sub = atoi(argv[2]);
        esp_err_t err = svc_gait_set_submode((uint8_t)sub);
        if (err != ESP_OK) {
            printf("sub failed: %s\n", esp_err_to_name(err));
            return 1;
        }
        printf("ok, submode %d\n", sub);
        return 0;
    }
    if (strcmp(argv[1], "send") == 0) {
        if (argc != 4) {
            print_usage();
            return 1;
        }
        if (!s_ctx.ble_ready) {
            printf("ble link not ready\n");
            return 1;
        }
        int x = atoi(argv[2]);
        int y = atoi(argv[3]);
        if (x < 0 || x > 255 || y < 0 || y > 255) {
            printf("x/y must be 0-255\n");
            return 1;
        }
        uint8_t pkt[GOBLE_BASE_LEN + 1];
        size_t len = build_packet(pkt, (uint8_t)x, (uint8_t)y, 0);
        gait_ble_send(pkt, len);
        printf("sent x=%d y=%d (%u bytes)\n", x, y, (unsigned)len);
        return 0;
    }
    if (strcmp(argv[1], "status") == 0) {
        svc_gait_motion_t m;
        if (svc_gait_get_motion(&m) != ESP_OK) {
            printf("service not ready\n");
            return 1;
        }
        printf("motion: %s%s\n", motion_name((uint8_t)m),
               s_ctx.btn_cycles_left > 0 ? " (btn injecting)" : "");
        return 0;
    }
    if (strcmp(argv[1], "ble") == 0) {
        if (s_ctx.ble_ready) {
            printf("ble: connected peer=%02X:%02X:%02X:%02X:%02X:%02X val_handle=%u\n",
                   s_ctx.peer_addr.val[5], s_ctx.peer_addr.val[4], s_ctx.peer_addr.val[3],
                   s_ctx.peer_addr.val[2], s_ctx.peer_addr.val[1], s_ctx.peer_addr.val[0],
                   s_ctx.val_handle);
        } else if (s_ctx.scanning) {
            printf("ble: scanning (name filter=\"%s\")\n", CONFIG_SVC_GAIT_BLE_NAME);
        } else if (s_ctx.conn_handle >= 0) {
            printf("ble: connected, discovering...\n");
        } else {
            printf("ble: idle (stack not synced or link down)\n");
        }
        return 0;
    }

    print_usage();
    return 1;
}

void svc_gait_register_console_cmds(void)
{
    const esp_console_cmd_t cmd = {
        .command = "gait",
        .help = "Hexapod gait control: gait fwd|back|left|right|stop|walk|dance|sub|send|status|ble",
        .func = cmd_gait,
    };
    if (console_cmd_add(&cmd) != ESP_OK) {
        ESP_LOGW(TAG, "register 'gait' cmd failed");
    }
}

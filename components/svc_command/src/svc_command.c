/**
 * @file    svc_command.c
 * @brief   本地指令解析与执行（方向 + 步数/时长），未命中交由云端对话兜底
 * @note    BLE 摇杆协议没有"步数"概念，"N 步"按 N * step_ms 连续行走实现；
 *          ATmega 1s 收不到包自动站定，是最后一道安全兜底。
 */
#include "svc_command.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "console_cmd.h"
#include "svc_gait.h"
#include "svc_audio.h"

static const char *TAG = "svc_cmd";

#define TEXT_MAX_LEN        128
#define DEFAULT_STEP_MS     400

typedef struct {
    bool                initialized;
    bool                active;         /* 有动作正在执行 */
    uint32_t            step_ms;        /* 单步时长（可现场调整） */
    esp_timer_handle_t  timer;          /* 动作结束定时器 */
    svc_gait_motion_t   motion;
    uint64_t            start_us;
    uint32_t            duration_ms;
} svc_cmd_ctx_t;

static svc_cmd_ctx_t s_ctx;

/* ---- 工具 ---- */

static const char *motion_name(svc_gait_motion_t m)
{
    switch (m) {
    case SVC_GAIT_MOTION_FORWARD:    return "forward";
    case SVC_GAIT_MOTION_BACKWARD:   return "backward";
    case SVC_GAIT_MOTION_TURN_LEFT:  return "left";
    case SVC_GAIT_MOTION_TURN_RIGHT: return "right";
    default:                         return "stop";
    }
}

static bool has(const char *text, const char *kw)
{
    return strstr(text, kw) != NULL;
}

/* 解析数量：优先阿拉伯数字，其次中文数字；都没有则取 def */
static int parse_count(const char *text, int def)
{
    for (const char *p = text; *p != '\0'; p++) {
        if (*p >= '0' && *p <= '9') {
            return atoi(p);
        }
    }

    static const struct {
        const char *word;
        int         value;
    } cn[] = {
        { "十", 10 }, { "两", 2 }, { "二", 2 }, { "三", 3 }, { "四", 4 },
        { "五", 5 },  { "六", 6 }, { "七", 7 }, { "八", 8 }, { "九", 9 },
        { "一", 1 },
    };
    for (size_t i = 0; i < sizeof(cn) / sizeof(cn[0]); i++) {
        if (has(text, cn[i].word)) {
            return cn[i].value;
        }
    }
    return def;
}

/* 方向识别：先长词/易混词，再单字兜底。
 * 注意"走开/滚开"必须在前进块的"走"之前判定（backward 块在前保证顺序） */
static bool parse_motion(const char *text, svc_gait_motion_t *out)
{
    if (has(text, "后退") || has(text, "往后") || has(text, "向后") ||
        has(text, "退后") || has(text, "后面") ||
        has(text, "走开") || has(text, "滚开") || has(text, "倒退")) {
        *out = SVC_GAIT_MOTION_BACKWARD;
        return true;
    }
    if (has(text, "左转") || has(text, "往左") || has(text, "向左") || has(text, "左") ||
        has(text, "左拐")) {
        *out = SVC_GAIT_MOTION_TURN_LEFT;
        return true;
    }
    if (has(text, "右转") || has(text, "往右") || has(text, "向右") || has(text, "右") ||
        has(text, "右拐")) {
        *out = SVC_GAIT_MOTION_TURN_RIGHT;
        return true;
    }
    if (has(text, "前进") || has(text, "往前") || has(text, "向前") ||
        has(text, "前走") || has(text, "走") ||
        has(text, "跑") || has(text, "过来") || has(text, "回来")) {
        *out = SVC_GAIT_MOTION_FORWARD;
        return true;
    }
    return false;
}

/* 模式类指令：跳舞 / 走路模式 / 换步法（ATmega 侧模式切换，非时长型动作） */
static bool parse_mode(const char *text)
{
    if (has(text, "跳舞") || has(text, "跳个舞") || has(text, "跳支舞") ||
        has(text, "扭一扭") || has(text, "扭一个") || has(text, "舞蹈")) {
        if (!svc_gait_ble_ready()) {
            ESP_LOGW(TAG, "BLE link not ready, dance ignored");
            return true;                        /* 语义已理解，只是链路不通 */
        }
        svc_gait_enter_dance();
        ESP_LOGI(TAG, "dance mode");
        svc_audio_play_tone(SVC_TONE_OK);
        return true;
    }
    if (has(text, "走路模式") || has(text, "正常模式") || has(text, "不跳了")) {
        if (!svc_gait_ble_ready()) {
            ESP_LOGW(TAG, "BLE link not ready, walk mode ignored");
            return true;
        }
        svc_gait_enter_walk();
        ESP_LOGI(TAG, "walk mode");
        svc_audio_play_tone(SVC_TONE_OK);
        return true;
    }
    if (has(text, "换步态") || has(text, "换步法") || has(text, "换个步法") ||
        has(text, "换个走法")) {
        if (!svc_gait_ble_ready()) {
            ESP_LOGW(TAG, "BLE link not ready, submode ignored");
            return true;
        }
        static uint8_t submode = 0;             /* 循环 1~4 */
        submode = (uint8_t)(submode % 4 + 1);
        svc_gait_set_submode(submode);
        ESP_LOGI(TAG, "submode -> %u", submode);
        svc_audio_play_tone(SVC_TONE_OK);
        return true;
    }
    return false;
}

/* ---- 执行 ---- */

static void finish_cb(void *arg)
{
    (void)arg;
    svc_gait_set_motion(SVC_GAIT_MOTION_STOP);
    s_ctx.active = false;
    ESP_LOGI(TAG, "done, stopped");
}

static void execute(svc_gait_motion_t motion, uint32_t duration_ms)
{
    esp_timer_stop(s_ctx.timer);        /* 新指令抢占旧指令 */

    if (!svc_gait_ble_ready()) {
        ESP_LOGW(TAG, "BLE link not ready, %s ignored", motion_name(motion));
        svc_gait_set_motion(SVC_GAIT_MOTION_STOP);
        s_ctx.active = false;
        return;
    }

    s_ctx.motion      = motion;
    s_ctx.duration_ms = duration_ms;
    s_ctx.active      = true;
    s_ctx.start_us    = (uint64_t)esp_timer_get_time();

    svc_gait_set_motion(motion);
    esp_timer_start_once(s_ctx.timer, (uint64_t)duration_ms * 1000);
    ESP_LOGI(TAG, "%s, %u ms", motion_name(motion), (unsigned)duration_ms);
    /* 执行确认音：让用户立刻感知"它听懂了"（音频服务关闭时为空实现） */
    svc_audio_play_tone(SVC_TONE_OK);
}

/* ---- 生命周期 ---- */

esp_err_t svc_command_init(void)
{
    ESP_RETURN_ON_FALSE(!s_ctx.initialized, ESP_ERR_INVALID_STATE, TAG, "already init");

    s_ctx.step_ms = (CONFIG_SVC_COMMAND_STEP_MS > 0) ? CONFIG_SVC_COMMAND_STEP_MS
                                                    : DEFAULT_STEP_MS;

    const esp_timer_create_args_t args = {
        .callback = finish_cb,
        .name     = "svc_cmd",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&args, &s_ctx.timer), TAG, "timer create failed");

    s_ctx.initialized = true;
    ESP_LOGI(TAG, "init done (step=%u ms)", (unsigned)s_ctx.step_ms);
    return ESP_OK;
}

esp_err_t svc_command_start(void)
{
    ESP_RETURN_ON_FALSE(s_ctx.initialized, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    return ESP_OK;
}

esp_err_t svc_command_stop(void)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_timer_stop(s_ctx.timer);
    svc_gait_set_motion(SVC_GAIT_MOTION_STOP);
    s_ctx.active = false;
    return ESP_OK;
}

/* ---- 业务 ---- */

bool svc_command_handle_text(const char *text)
{
    if (!s_ctx.initialized || text == NULL || text[0] == '\0') {
        return false;
    }

    /* 停止类指令最高优先级（含否定句防误判："别过来"不能被"过来"带成前进） */
    if (has(text, "停") || has(text, "别动") || has(text, "站住") || has(text, "不要动") ||
        has(text, "别走") || has(text, "别跑") || has(text, "别过来")) {
        ESP_LOGI(TAG, "stop command");
        svc_command_stop();
        return true;
    }

    /* 模式类：跳舞/走路模式/换步法 */
    if (parse_mode(text)) {
        return true;
    }

    svc_gait_motion_t motion;
    if (!parse_motion(text, &motion)) {
        return false;
    }

    uint32_t duration_ms;
    if (has(text, "秒")) {
        int sec = parse_count(text, 1);
        duration_ms = (sec > 0) ? (uint32_t)sec * 1000 : 1000;
    } else {
        int steps = parse_count(text, 1);
        if (steps > CONFIG_SVC_COMMAND_MAX_STEPS) {
            steps = CONFIG_SVC_COMMAND_MAX_STEPS;
        }
        duration_ms = (uint32_t)steps * s_ctx.step_ms;
    }

    if (duration_ms > CONFIG_SVC_COMMAND_MAX_MS) {
        duration_ms = CONFIG_SVC_COMMAND_MAX_MS;
    }
    if (duration_ms == 0) {
        duration_ms = s_ctx.step_ms;
    }

    execute(motion, duration_ms);
    return true;
}

/* ---- 控制台 ---- */

/* ASCII 快捷别名（终端打不了中文时用）：cmd fwd|back|left|right [步数] */
static const struct {
    const char       *name;
    svc_gait_motion_t motion;
} k_motion_alias[] = {
    { "fwd",   SVC_GAIT_MOTION_FORWARD },
    { "back",  SVC_GAIT_MOTION_BACKWARD },
    { "left",  SVC_GAIT_MOTION_TURN_LEFT },
    { "right", SVC_GAIT_MOTION_TURN_RIGHT },
};

static int cmd_handler(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: cmd <指令> | cmd fwd|back|left|right [steps] | cmd stop | "
               "cmd stepms [ms] | cmd status\n"
               "supported: 走两步/跑三秒/后退/左转/停/别跑/跳个舞/走路模式/换步法/过来/走开...\n");
        return 1;
    }

    /* ASCII 别名：动作 + 可选步数（默认 1），走与中文指令相同的执行路径 */
    for (size_t i = 0; i < sizeof(k_motion_alias) / sizeof(k_motion_alias[0]); i++) {
        if (strcmp(argv[1], k_motion_alias[i].name) == 0) {
            int steps = (argc >= 3) ? atoi(argv[2]) : 1;
            if (steps <= 0) {
                steps = 1;
            }
            if (steps > CONFIG_SVC_COMMAND_MAX_STEPS) {
                steps = CONFIG_SVC_COMMAND_MAX_STEPS;
            }
            execute(k_motion_alias[i].motion,
                    (uint32_t)steps * s_ctx.step_ms);
            printf("exec: %s x%d (%u ms)\n", k_motion_alias[i].name, steps,
                   (unsigned)(steps * s_ctx.step_ms));
            return 0;
        }
    }

    if (strcmp(argv[1], "stop") == 0) {
        svc_command_stop();
        printf("stopped\n");
        return 0;
    }

    if (strcmp(argv[1], "stepms") == 0) {
        if (argc >= 3) {
            int v = atoi(argv[2]);
            if (v > 0) {
                s_ctx.step_ms = (uint32_t)v;
            }
        }
        printf("step_ms=%u\n", (unsigned)s_ctx.step_ms);
        return 0;
    }

    if (strcmp(argv[1], "status") == 0) {
        if (s_ctx.active) {
            uint64_t elapsed_ms = ((uint64_t)esp_timer_get_time() - s_ctx.start_us) / 1000;
            printf("active: %s, elapsed=%u/%u ms\n", motion_name(s_ctx.motion),
                   (unsigned)elapsed_ms, (unsigned)s_ctx.duration_ms);
        } else {
            printf("idle\n");
        }
        return 0;
    }

    /* 其余参数拼成一条文本，便于控制台直接测试解析 */
    char text[TEXT_MAX_LEN] = { 0 };
    size_t used = 0;
    for (int i = 1; i < argc; i++) {
        int n = snprintf(text + used, sizeof(text) - used, "%s%s",
                         (i > 1) ? " " : "", argv[i]);
        if (n < 0 || (size_t)n >= sizeof(text) - used) {
            break;
        }
        used += (size_t)n;
    }

    if (svc_command_handle_text(text)) {
        printf("handled: %s\n", text);
        return 0;
    }
    printf("not a command: %s\n", text);
    return 1;
}

void svc_command_register_console_cmds(void)
{
    const esp_console_cmd_t cmd = {
        .command = "cmd",
        .help    = "Motion command: cmd <中文指令> | cmd fwd|back|left|right [steps] | cmd stop | cmd stepms [ms] | cmd status",
        .func    = cmd_handler,
    };
    if (console_cmd_add(&cmd) != ESP_OK) {
        ESP_LOGW(TAG, "console cmd register failed");
    }
}

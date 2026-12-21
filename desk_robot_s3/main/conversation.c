/**
 * @file    conversation.c
 * @brief   对话状态机实现（纯事件驱动，esp_event handler 内做状态转移）
 *
 * 状态流（P2）：
 *   BOOT → NET_WAIT → (WiFi) → STANDBY → (KEY0/唤醒词) → LISTENING
 *        → (VAD断句) → RECOGNIZING → (ASR结果) → THINKING
 *        → (LLM function calling) → 台词 TTS 播放与动作执行并行
 *        → (播放完且动作未完) → EXECUTING → (动作完成) → 完成短语 → SPEAKING
 *        → (播放完成) → STANDBY
 * 连续模式（CONFIG_CHAT_CONTINUOUS，默认开）：
 *   SPEAKING → (播放完成) → LISTENING（免按键连续对话，静音超时回 STANDBY）
 * 本地反射层：
 *   停止类安全词不过云端；断网时整条本地指令解析兜底
 */
#include "conversation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_console.h"
#include "app_events.h"
#include "app_types.h"
#include "console_cmd.h"
#include "svc_audio.h"
#include "svc_ai_chat.h"
#include "svc_command.h"
#include "svc_status.h"
#include "svc_wifi.h"

static const char *TAG = "conversation";

/* ---- 超时参数 ---- */
#define LISTEN_TIMEOUT_MS       15000   /* LISTENING 无语音超时 */
#define THINK_TIMEOUT_MS        30000   /* RECOGNIZING/THINKING 云端超时 */
#define EXEC_TIMEOUT_MS         30000   /* EXECUTING 动作执行兜底超时 */
#define ASR_EMPTY_REPROMPT_MAX  2       /* 连续 ASR 空结果上限，超过则回待机 */

#define ARRAY_SIZE(a)           (sizeof(a) / sizeof((a)[0]))

/* ---- 本地短语池：不问云端、随机轮换，保证反应快又有宠物感 ----
 * 完成语在 CHAT_ACTION_DONE 后播；提示语在 ASR 空结果后播 */
static const char *PHRASE_DONE[] = {
    "走完啦！", "呼——到位！", "搞定！", "看，我很棒吧？",
};
static const char *PHRASE_REPROMPT[] = {
    "我没听清，再说一遍好吗？", "嗯？你说啥？没听清呢", "咦，再说一次好吗？",
};
static const char *PHRASE_STOP_ACK[] = {
    "好哒好哒，停啦！", "停好啦！", "收到，站定了！",
};

/* ---- 私有状态 ---- */
typedef struct {
    volatile chat_state_t state;
    esp_timer_handle_t    timeout_timer;    /* LISTENING/THINKING 超时 */
    esp_timer_handle_t    rec_delay_timer;  /* 提示音播完后延迟开录音 */
    uint8_t               asr_empty_cnt;    /* 连续 ASR 空结果计数 */
    chat_action_t         pending_action;   /* 云端下发、执行中的动作 */
    bool                  exec_wait;        /* 台词播完后需进 EXECUTING 等动作完成 */
    bool                  action_done_early;/* 动作先于台词播完就结束了 */
} conversation_ctx_t;

static conversation_ctx_t s_ctx;

#define REC_DELAY_MS            350     /* TONE_WAKE 约 280ms，留余量 */

/* ============== 内部工具 ============== */

static void set_state(chat_state_t next);       /* 完整定义见下方 */
static void arm_timeout(uint64_t ms);

/* 计时型动作（走/转）：完成后需等 CHAT_ACTION_DONE */
static bool is_timed_action(chat_action_id_t id)
{
    return id == CHAT_ACT_WALK_FORWARD || id == CHAT_ACT_WALK_BACKWARD ||
           id == CHAT_ACT_TURN_LEFT || id == CHAT_ACT_TURN_RIGHT;
}

/* 播报本地短语池中的一句（伪随机轮换）：排队到 chat_worker 合成，
 * 成功后发 CHAT_TTS_READY → 播放。不能在事件循环里同步合成 */
static void speak_local_phrase(const char *const *pool, size_t n)
{
    uint32_t idx = (uint32_t)(esp_timer_get_time() / 1000) % n;
    arm_timeout(THINK_TIMEOUT_MS);
    set_state(CHAT_STATE_THINKING);
    svc_ai_chat_say_async(pool[idx]);
}

/* ASR 文本统一分流（真实语音与 sim 调试命令共用）：
 * 1) 断网：整条本地指令解析兜底（无 TTS，只提示音）
 * 2) 停止类安全词：本地立即执行，不过云端
 * 3) 其余交云端 LLM（function calling 决定动作与台词） */
static void handle_asr_text(const char *text)
{
    if (!svc_wifi_is_connected()) {
        ESP_LOGW(TAG, "offline: local fallback");
        if (svc_command_handle_text(text)) {
            esp_timer_stop(s_ctx.timeout_timer);
#if CONFIG_CHAT_CONTINUOUS
            set_state(CHAT_STATE_LISTENING);
            arm_timeout(LISTEN_TIMEOUT_MS);
            esp_timer_start_once(s_ctx.rec_delay_timer, REC_DELAY_MS * 1000);
#else
            set_state(CHAT_STATE_STANDBY);
#endif
        } else {
            svc_audio_play_tone(SVC_TONE_ERROR);
            set_state(CHAT_STATE_STANDBY);
        }
        return;
    }

    if (svc_command_is_stop_text(text)) {
        ESP_LOGI(TAG, "stop fast path: %s", text);
        svc_command_stop();
        speak_local_phrase(PHRASE_STOP_ACK, ARRAY_SIZE(PHRASE_STOP_ACK));
        return;
    }

    /* 把本地体力值喂给云端，支撑 LLM"累了/抱怨"的情绪表达 */
    char state[64];
    snprintf(state, sizeof(state), "[机器人状态] 体力:%d/100（数值越高越累）",
             (int)svc_command_get_fatigue());
    svc_ai_chat_set_robot_state(state);

    svc_ai_chat_ask(text);
    arm_timeout(THINK_TIMEOUT_MS);
    set_state(CHAT_STATE_THINKING);
}

static void set_state(chat_state_t next)
{
    if (s_ctx.state == next) {
        return;
    }
    s_ctx.state = next;
    ESP_LOGI(TAG, "state -> %d", (int)next);

    /* 广播状态变化（行为层等第三方据此联动，如云台动画） */
    int32_t st = (int32_t)next;
    esp_event_post(CHAT_EVENT, CHAT_STATE_CHANGED, &st, sizeof(st), 0);

    /* 状态指示灯（覆盖 svc_status 心跳，直观反映对话状态） */
    switch (next) {
    case CHAT_STATE_STANDBY:
        svc_status_set_led_mode(SVC_LED_BLINK, 500);
        break;
    case CHAT_STATE_LISTENING:
    case CHAT_STATE_RECOGNIZING:
        svc_status_set_led_mode(SVC_LED_BLINK, 100);    /* 快闪 */
        break;
    case CHAT_STATE_THINKING:
    case CHAT_STATE_SPEAKING:
        svc_status_set_led_mode(SVC_LED_ON, 0);
        break;
    case CHAT_STATE_EXECUTING:
        svc_status_set_led_mode(SVC_LED_BLINK, 200);
        break;
    default:
        svc_status_set_led_mode(SVC_LED_BLINK, 1000);
        break;
    }
}

/* 通用兜底：清理并回到待机 */
static void abort_to_standby(bool play_err_tone)
{
    esp_timer_stop(s_ctx.timeout_timer);
    svc_audio_stop_play();
    if (play_err_tone) {
        svc_audio_play_tone(SVC_TONE_ERROR);
    }
    set_state(CHAT_STATE_STANDBY);
}

/* ---- 超时定时器回调（esp_timer 任务上下文） ---- */
static void rec_delay_cb(void *arg)
{
    (void)arg;
    svc_audio_start_recording();
}

static void timeout_cb(void *arg)
{
    (void)arg;
    switch (s_ctx.state) {
    case CHAT_STATE_LISTENING:
        ESP_LOGW(TAG, "listen timeout");
        /* 结束录音（触发 END 事件，空数据走 STANDBY 分支） */
        svc_audio_stop_recording();
        break;
    case CHAT_STATE_RECOGNIZING:
    case CHAT_STATE_THINKING:
    case CHAT_STATE_EXECUTING:
        ESP_LOGW(TAG, "cloud/execute timeout");
        s_ctx.exec_wait = false;
        s_ctx.action_done_early = false;
        abort_to_standby(true);
        break;
    default:
        break;
    }
}

static void arm_timeout(uint64_t ms)
{
    esp_timer_stop(s_ctx.timeout_timer);
    esp_timer_start_once(s_ctx.timeout_timer, ms * 1000);
}

/* ASR 没听出词：宠物化提示语后重新聆听（连续空结果超过上限则回待机） */
static void reprompt_and_relisten(void)
{
    if (s_ctx.asr_empty_cnt >= ASR_EMPTY_REPROMPT_MAX) {
        ESP_LOGW(TAG, "asr empty x%d, back to standby", s_ctx.asr_empty_cnt);
        svc_audio_play_tone(SVC_TONE_ERROR);
        set_state(CHAT_STATE_STANDBY);
        return;
    }
    s_ctx.asr_empty_cnt++;
    ESP_LOGW(TAG, "asr empty, reprompt (%d/%d)",
             s_ctx.asr_empty_cnt, ASR_EMPTY_REPROMPT_MAX);
    speak_local_phrase(PHRASE_REPROMPT, ARRAY_SIZE(PHRASE_REPROMPT));
}

/* ============== 事件处理 ============== */

/* ---- 开始对话（KEY0 与语音唤醒共用入口） ---- */
static void start_listening(void)
{
    ESP_LOGI(TAG, "start conversation");
    s_ctx.asr_empty_cnt = 0;
    s_ctx.exec_wait = false;
    s_ctx.action_done_early = false;
    s_ctx.pending_action.id = CHAT_ACT_NONE;
    svc_audio_play_tone(SVC_TONE_WAKE);
    set_state(CHAT_STATE_LISTENING);
    arm_timeout(LISTEN_TIMEOUT_MS);
    /* 提示音与录音错开：避免咪头录到嘟嘟声污染 VAD/ASR */
    esp_timer_start_once(s_ctx.rec_delay_timer, REC_DELAY_MS * 1000);
}

/* ---- KEY_EVENT：KEY0 开始对话 / KEY1 打断播放 / KEY2 清空上下文 ---- */
static void on_key(int32_t id, void *data)
{
    uint8_t key = *(uint8_t *)data;
    if (id != KEY_PRESSED) {
        return;
    }
    if (key == 0 && s_ctx.state == CHAT_STATE_STANDBY) {
        start_listening();
    } else if (key == 1 && s_ctx.state == CHAT_STATE_SPEAKING) {
        ESP_LOGI(TAG, "KEY1: interrupt playback");
        svc_audio_stop_play();      /* DONE 事件负责回 STANDBY */
    } else if (key == 2) {
        svc_ai_chat_reset_context();
        svc_audio_play_tone(SVC_TONE_OK);
    }
}

/* ---- AUDIO_EVENT ---- */
static void on_audio(int32_t id, void *data)
{
    (void)data;
    switch (id) {
    case AUDIO_WAKE_WORD_DETECTED:
        /* 伪唤醒：待机时喊出命令词（默认"泡泡"），等价 KEY0 */
        if (s_ctx.state == CHAT_STATE_STANDBY) {
            ESP_LOGI(TAG, "wake word: start conversation");
            start_listening();
        }
        break;

    case AUDIO_VAD_SPEECH_START:
        ESP_LOGI(TAG, "vad: speech start");
        break;

    case AUDIO_VAD_SPEECH_END: {
        if (s_ctx.state != CHAT_STATE_LISTENING) {
            break;      /* 非监听态的会话结束（超时兜底已处理），忽略 */
        }
        esp_timer_stop(s_ctx.timeout_timer);
        const int16_t *pcm = NULL;
        size_t samples = 0;
        svc_audio_get_record_data(&pcm, &samples);
        if (samples == 0) {
            ESP_LOGW(TAG, "no speech captured");
#if !CONFIG_CHAT_CONTINUOUS
            svc_audio_play_tone(SVC_TONE_ERROR);
#endif
            set_state(CHAT_STATE_STANDBY);
            break;
        }
        svc_ai_chat_recognize(pcm, samples);
        arm_timeout(THINK_TIMEOUT_MS);
        set_state(CHAT_STATE_RECOGNIZING);
        break;
    }

    case AUDIO_PLAYBACK_DONE:
        if (s_ctx.state == CHAT_STATE_SPEAKING) {
            /* 动作比台词先结束：直接播完成反馈语 */
            if (s_ctx.action_done_early) {
                s_ctx.action_done_early = false;
                s_ctx.exec_wait = false;
                speak_local_phrase(PHRASE_DONE, ARRAY_SIZE(PHRASE_DONE));
                break;
            }
            /* 台词播完、动作还没完：进 EXECUTING 等动作完成事件。
             * 执行期间不开麦克风（六足电机声会污染 VAD/ASR，
             * 也正是旧版"没听清"人格分裂的根源） */
            if (s_ctx.exec_wait && svc_command_is_busy()) {
                ESP_LOGI(TAG, "action executing, waiting done");
                arm_timeout(EXEC_TIMEOUT_MS);
                set_state(CHAT_STATE_EXECUTING);
                break;
            }
            s_ctx.exec_wait = false;
#if CONFIG_CHAT_CONTINUOUS
            /* 连续对话：播完自动重新监听（延迟开录避开喇叭尾音） */
            ESP_LOGI(TAG, "continuous: relisten");
            set_state(CHAT_STATE_LISTENING);
            arm_timeout(LISTEN_TIMEOUT_MS);
            esp_timer_start_once(s_ctx.rec_delay_timer, REC_DELAY_MS * 1000);
#else
            set_state(CHAT_STATE_STANDBY);
#endif
        }
        break;

    case AUDIO_ERROR:
        ESP_LOGE(TAG, "audio error");
        if (s_ctx.state == CHAT_STATE_LISTENING) {
            abort_to_standby(true);
        }
        break;

    default:
        break;
    }
}

/* ---- CHAT_EVENT ---- */
static void on_chat(int32_t id, void *data)
{
    switch (id) {
    case CHAT_ASR_RESULT: {
        if (s_ctx.state != CHAT_STATE_RECOGNIZING) {
            break;
        }
        chat_text_t *text = (chat_text_t *)data;
        if (strlen(text->text) == 0) {
            reprompt_and_relisten();
            break;
        }
        s_ctx.asr_empty_cnt = 0;
        /* 统一分流：停词快通道 / 断网本地兜底 / 云端 LLM function calling */
        handle_asr_text(text->text);
        break;
    }

    case CHAT_LLM_REPLY: {
        chat_text_t *text = (chat_text_t *)data;
        ESP_LOGI(TAG, "reply: %s", text->text);
        break;
    }

    case CHAT_ACTION: {
        /* LLM function calling 下发的动作：立即执行（边说边动）。
         * THINKING 为主路径；STANDBY 兼容控制台直调 chat ask 的调试场景 */
        chat_action_t *act = (chat_action_t *)data;
        if (s_ctx.state != CHAT_STATE_THINKING &&
            s_ctx.state != CHAT_STATE_STANDBY &&
            s_ctx.state != CHAT_STATE_SPEAKING) {
            break;
        }
        s_ctx.pending_action = *act;
        s_ctx.exec_wait = false;
        s_ctx.action_done_early = false;
        esp_err_t err = svc_command_execute_action(act);
        s_ctx.exec_wait = (err == ESP_OK) && is_timed_action(act->id);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "cloud action %d rejected: %s",
                     (int)act->id, esp_err_to_name(err));
        }
        break;
    }

    case CHAT_ACTION_DONE: {
        if (s_ctx.state == CHAT_STATE_EXECUTING) {
            /* 动作完成 → 播本地完成短语（"走完啦"），播完回 LISTENING/STANDBY */
            s_ctx.exec_wait = false;
            speak_local_phrase(PHRASE_DONE, ARRAY_SIZE(PHRASE_DONE));
        } else if (s_ctx.state == CHAT_STATE_SPEAKING ||
                   s_ctx.state == CHAT_STATE_THINKING) {
            /* 台词还没播完动作就结束了：标记后由播放完成分支接手 */
            s_ctx.action_done_early = true;
        }
        break;
    }

    case CHAT_TTS_READY: {
        /* 入口日志：TTS 就绪事件是否到达、到达时状态机处于什么状态，
         * 用于排查"事件静默跳过"（如状态机卡在 NET_WAIT） */
        ESP_LOGI(TAG, "tts ready (state=%d)", (int)s_ctx.state);
        /* THINKING：语音流程；STANDBY：控制台 chat ask 直调（绕过状态机） */
        if (s_ctx.state != CHAT_STATE_THINKING &&
            s_ctx.state != CHAT_STATE_STANDBY) {
            break;
        }
        const int16_t *pcm = NULL;
        size_t samples = 0;
        svc_ai_chat_get_tts_data(&pcm, &samples);
        if (samples == 0) {
            abort_to_standby(true);
            break;
        }
        esp_timer_stop(s_ctx.timeout_timer);
        svc_audio_play_pcm(pcm, samples);   /* 完成后发 AUDIO_PLAYBACK_DONE */
        set_state(CHAT_STATE_SPEAKING);
        break;
    }

    case CHAT_ERROR:
        abort_to_standby(true);
        break;

    case CHAT_ASR_EMPTY:
        /* ASR 未听出词（云端 400 ASR_RESPONSE_HAVE_NO_WORDS / 空文本） */
        if (s_ctx.state != CHAT_STATE_RECOGNIZING) {
            break;
        }
        reprompt_and_relisten();
        break;

    default:
        break;
    }
}

/* ---- WiFi 事件 ---- */
static void on_wifi(int32_t id, void *data)
{
    (void)data;
    if (id == WIFI_GOT_IP) {
        ESP_LOGI(TAG, "network ready");
        if (s_ctx.state == CHAT_STATE_NET_WAIT) {
            svc_audio_play_tone(SVC_TONE_OK);
            set_state(CHAT_STATE_STANDBY);
        }
    } else if (id == WIFI_DISCONNECTED) {
        ESP_LOGW(TAG, "network lost");
        if (s_ctx.state != CHAT_STATE_NET_WAIT && s_ctx.state != CHAT_STATE_BOOT) {
            svc_audio_stop_recording();
            svc_audio_stop_play();
            set_state(CHAT_STATE_NET_WAIT);
        }
    }
}

/* ---- 统一事件分发器 ---- */
static void event_dispatch(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == KEY_EVENT) {
        on_key(id, data);
    } else if (base == AUDIO_EVENT) {
        on_audio(id, data);
    } else if (base == CHAT_EVENT) {
        on_chat(id, data);
    } else if (base == APP_WIFI_EVENT) {
        on_wifi(id, data);
    }
}

/* ============== 公开 API ============== */

/* ---- 调试：模拟 ASR 结果注入（跳过录音/识别，走与真实语音相同的分流逻辑） ---- */
static int cmd_sim(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: sim <asr text>\n"
               "  e.g. sim nihao        -> LLM (tool calling) path\n"
               "       sim <中文>       -> stop fast path / LLM (needs UTF-8 terminal)\n"
               "  offline: full local command fallback\n");
        return 1;
    }
    size_t len = 1;
    for (int i = 1; i < argc; i++) {
        len += strlen(argv[i]) + 1;
    }
    char *text = malloc(len);
    if (text == NULL) {
        printf("oom\n");
        return 1;
    }
    text[0] = '\0';
    for (int i = 1; i < argc; i++) {
        strcat(text, argv[i]);
        if (i < argc - 1) {
            strcat(text, " ");
        }
    }
    ESP_LOGI(TAG, "sim asr text: \"%s\"", text);
    /* 与 CHAT_ASR_RESULT 完全相同的分流（停词快通道/断网兜底/云端 LLM） */
    handle_asr_text(text);
    free(text);
    return 0;
}

void conversation_init(void)
{
    /* 超时定时器 */
    const esp_timer_create_args_t timer_args = {
        .callback = &timeout_cb,
        .name = "chat_timeout",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_ctx.timeout_timer));

    /* 提示音延迟开录音定时器 */
    const esp_timer_create_args_t rec_timer_args = {
        .callback = &rec_delay_cb,
        .name = "rec_delay",
    };
    ESP_ERROR_CHECK(esp_timer_create(&rec_timer_args, &s_ctx.rec_delay_timer));

    /* 订阅四类事件（默认事件循环） */
    ESP_ERROR_CHECK(esp_event_handler_instance_register(KEY_EVENT, ESP_EVENT_ANY_ID,
                                                        event_dispatch, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(AUDIO_EVENT, ESP_EVENT_ANY_ID,
                                                        event_dispatch, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(CHAT_EVENT, ESP_EVENT_ANY_ID,
                                                        event_dispatch, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(APP_WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        event_dispatch, NULL, NULL));

    /* 注册 ASR 注入调试命令（命令行验证语音分流链路） */
    const esp_console_cmd_t sim_cmd = {
        .command = "sim",
        .help    = "Simulate ASR text: sim <text> (local motion cmd first, else LLM)",
        .func    = cmd_sim,
    };
    ESP_ERROR_CHECK(console_cmd_add(&sim_cmd));

    s_ctx.state = CHAT_STATE_NET_WAIT;
    ESP_LOGI(TAG, "conversation state machine ready");

    /* 启动竞态兜底：svc_wifi_start 先于本函数执行，若 WiFi 已在 handler
     * 注册之前拿到 IP，GOT_IP 事件会被静默丢弃，状态机将永远停在 NET_WAIT，
     * 后续 TTS_READY/唤醒词/按键全部被状态门静默跳过。此处查询真实连接
     * 状态主动补齐，晚到联网仍走正常 on_wifi 流程 */
    if (svc_wifi_is_connected()) {
        ESP_LOGI(TAG, "network ready (late join)");
        set_state(CHAT_STATE_STANDBY);
    }
}

void conversation_reset(void)
{
    svc_ai_chat_reset_context();
    if (s_ctx.state == CHAT_STATE_NET_WAIT) {
        return;     /* 网络未就绪，保持等待 */
    }
    abort_to_standby(false);
}

chat_state_t conversation_get_state(void)
{
    return s_ctx.state;
}

/**
 * @file    svc_command.h
 * @brief   本地指令解析与执行：把 ASR 文本（"向前走两步"/"停"）翻译成步态动作
 * @note    命中时直接驱动 svc_gait，不经过云端 LLM；未命中返回 false，
 *          由调用方继续走原来的对话流程。
 */
#ifndef SVC_COMMAND_H
#define SVC_COMMAND_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 生命周期 API ---- */

/**
 * @brief  初始化（创建动作定时器，不启动任务）
 */
esp_err_t svc_command_init(void);

/**
 * @brief  启动（无独立任务，仅置运行标志）
 */
esp_err_t svc_command_start(void);

/**
 * @brief  停止当前动作并停用服务
 */
esp_err_t svc_command_stop(void);

/**
 * @brief  注册控制台命令（cmd <文本> / cmd stepms <ms> / cmd status）
 */
void svc_command_register_console_cmds(void);

/* ---- 业务 API ---- */

/**
 * @brief  解析并执行一条文本指令
 * @param  text  ASR 识别文本（UTF-8）
 * @return true  已识别为动作指令并执行（包括"停"）
 * @return false 不是动作指令，调用方应继续走对话流程
 * @note   联网时仅作为"停"类安全词快通道与断网降级使用；正常动作由
 *         云端 LLM function calling 下发，经 svc_command_execute_action 执行
 */
bool svc_command_handle_text(const char *text);

/**
 * @brief  停止类安全词检测（停/别动/站住/别走...），命中应立即本地执行不过云端
 */
bool svc_command_is_stop_text(const char *text);

/**
 * @brief  执行云端 LLM 下发的结构化动作（CHAT_ACTION 事件载荷）
 * @return ESP_OK                    已下发（计时型动作完成后发布 CHAT_ACTION_DONE）
 * @return ESP_ERR_INVALID_STATE     BLE 链路未就绪，动作被忽略
 * @return ESP_ERR_NOT_SUPPORTED     不支持的动作
 */
esp_err_t svc_command_execute_action(const chat_action_t *action);

/**
 * @brief  是否有计时型动作正在执行（对话状态机 EXECUTING 等待依据）
 */
bool svc_command_is_busy(void);

/**
 * @brief  当前体力值 0~100（每次动作增加，随时间衰减；喂给 LLM 上下文做情绪依据）
 */
uint8_t svc_command_get_fatigue(void);

#ifdef __cplusplus
}
#endif

#endif /* SVC_COMMAND_H */

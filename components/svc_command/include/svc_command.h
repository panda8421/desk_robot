/**
 * @file    svc_command.h
 * @brief   本地指令解析与执行：把 ASR 文本（"向前走两步"/"停"）翻译成步态动作
 * @note    命中时直接驱动 svc_gait，不经过云端 LLM；未命中返回 false，
 *          由调用方继续走原来的对话流程。
 */
#ifndef SVC_COMMAND_H
#define SVC_COMMAND_H

#include <stdbool.h>
#include "esp_err.h"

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
 */
bool svc_command_handle_text(const char *text);

#ifdef __cplusplus
}
#endif

#endif /* SVC_COMMAND_H */

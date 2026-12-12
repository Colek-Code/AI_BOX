/**
 * @file    qwen_service_internal.h
 * @brief   Qwen 服务内部跨编译单元协作接口（纯无状态诊断命名与文本/错误事件发布）。
 * @note    仅限 modules/integrations/qwen/ 内部使用；禁止跨模块 extern 全局变量。
 */

#ifndef QWEN_SERVICE_INTERNAL_H
#define QWEN_SERVICE_INTERNAL_H

#include "config/app_config.h"
#include "qwen_service.h"
#include "qwen_cmd.h"
#include "framework/d_event_bus.h"
#include "framework/d_log.h"
#include <stdint.h>

#define QWEN_TEXT_EVENT_MAX_LEN   D_EVENT_DATA_MAX
#define QWEN_CMD_CHANGE_TEXT      "change"

#ifdef D_QWEN_TRACE_ENABLE
#define QWEN_TRACE(fmt, ...) LOGD("QWEN", fmt, ##__VA_ARGS__)
#else
#define QWEN_TRACE(fmt, ...) do { } while (0)
#endif

/**
 * @brief 借用服务状态诊断名称。
 * @param[in] state 服务状态。
 * @return 静态状态名，未知值返回 UNKNOWN。
 */
const char *qwen_state_name(qwen_state_e state);

/**
 * @brief 仅记录标签和最终文本长度。
 * @param[in] label 可空诊断标签。
 * @param[in] text 可空零结尾文本。
 */
void qwen_log_final_text(const char *label, const char *text);

/**
 * @brief 按事件类型与长度选择同步借用发布或异步值投递。
 * @param[in] event_id ASR 或 LLM 文本事件。
 * @param[in] label 可空日志标签。
 * @param[in] text 可空零结尾文本。
 */
void qwen_post_text_event(d_event_id_t event_id, const char *label, const char *text);

/**
 * @brief 以值载荷异步投递服务错误。
 * @param[in] code 错误码。
 */
void qwen_post_error_event(int32_t code);

/**
 * @brief 借用 MMI 事件诊断名称。
 * @param[in] event MMI 事件编号。
 * @return 静态名称，未列值返回 UNKNOWN。
 */
const char *qwen_mmi_event_name(uint32_t event);
/**
 * @brief 输出 SDK 错误事件的数值码、公开诊断文本和会话标识。
 * @param[in] param 仅 ERROR 事件借用的 c_mmi_err_info_t，可为空。
 * @param[in] generation 进入回调时的会话代次。
 * @param[in] round 当前对话轮次。
 * @note 名称与说明仅在回调内匹配固定白名单，未知内容统一遮蔽。
 */
void qwen_log_mmi_error(const void *param, uint32_t generation, uint32_t round);

/**
 * @brief 借用 WiFi、NTP 与 WSS 总线事件名称。
 * @param[in] event 服务事件编号。
 * @return 静态事件名或 UNKNOWN。
 */
const char *qwen_service_event_name(uint32_t event);

/**
 * @brief 识别未知域中固定 change 兼容命令。
 * @param[in] msg 可空命令值对象。
 * @return 匹配返回 1，否则为 0。
 */
uint8_t qwen_cmd_is_general_change(const qwen_cmd_msg_t *msg);

#endif /* QWEN_SERVICE_INTERNAL_H */

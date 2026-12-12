/**
 * @file    qwen_service_diag.c
 * @brief   Qwen 服务纯无状态诊断命名、命令匹配与文本/错误事件发布单元。
 * @note    本单元不持有锁、不访问 s_qwen_ctx / s_session 状态机上下文。
 */

#include "config/app_config.h"

#if D_FEATURE_QWEN

#include "qwen_service_internal.h"
#include "framework/d_event_bus.h"
#include "framework/d_log.h"
#include <stdint.h>
#include <string.h>

#ifndef CONFIG_PLATFORM_AC7911
#define CONFIG_PLATFORM_AC7911 1
#endif
#include "sdk/include/c_mmi.h"

#define TAG "QWEN"

/**
 * @brief 借用服务状态诊断名称。
 * @param[in] state 服务状态。
 * @return 静态状态名，未知值返回 UNKNOWN。
 */
const char *qwen_state_name(qwen_state_e state)
{
    switch (state) {
    case QWEN_STATE_IDLE:
        return "IDLE";
    case QWEN_STATE_REGISTERING:
        return "REGISTERING";
    case QWEN_STATE_TOKEN_REQ:
        return "TOKEN_REQ";
    case QWEN_STATE_CONNECTING:
        return "CONNECTING";
    case QWEN_STATE_READY:
        return "READY";
    case QWEN_STATE_LISTENING:
        return "LISTENING";
    case QWEN_STATE_THINKING:
        return "THINKING";
    case QWEN_STATE_PLAYING:
        return "PLAYING";
    case QWEN_STATE_ERROR:
        return "ERROR";
    default:
        return "UNKNOWN";
    }
}

/**
 * @brief 仅记录标签和最终文本长度。
 * @param[in] label 可空诊断标签。
 * @param[in] text 可空零结尾文本。
 */
void qwen_log_final_text(const char *label, const char *text)
{
    LOGI(TAG, "%s len=%u", label != NULL ? label : "text",
         text != NULL ? (unsigned)strlen(text) : 0U);
}

/**
 * @brief 按事件类型与长度选择同步借用发布或异步值投递。
 * @param[in] event_id ASR 或 LLM 文本事件。
 * @param[in] label 可空日志标签。
 * @param[in] text 可空零结尾文本。
 * @note LLM 与超出异步容量的文本同步发布；消费者不得在回调后保留原指针，事件长度受 uint16_t 上限约束。
 */
void qwen_post_text_event(d_event_id_t event_id, const char *label, const char *text)
{
    char payload[QWEN_TEXT_EVENT_MAX_LEN];
    size_t raw_len;
    size_t copy_len;
    uint8_t truncated;

    if ((text == NULL) || (text[0] == '\0')) {
        QWEN_TRACE("%s skipped: empty", (label != NULL) ? label : "text");
        return;
    }

    raw_len = strlen(text);
    truncated = 0U;
    copy_len = raw_len;

    if ((event_id == EVT_QWEN_LLM_PARTIAL_RESULT) ||
        (event_id == EVT_QWEN_LLM_RESULT)) {
        QWEN_TRACE("%s sync len=%u",
                   (label != NULL) ? label : "text",
                   (unsigned)raw_len);
        d_event_publish(event_id, text,
                        (uint16_t)((raw_len < 0xFFFFU) ?
                                   (raw_len + 1U) : 0xFFFFU));
        return;
    }

    if (copy_len >= sizeof(payload)) {
        copy_len = sizeof(payload) - 1U;
        truncated = 1U;
    }

    if (truncated != 0U) {
        LOGW(TAG, "%s async limit: raw=%u max=%u, publish sync",
             (label != NULL) ? label : "text",
             (unsigned)raw_len,
             (unsigned)sizeof(payload));
        d_event_publish(event_id, text, (uint16_t)((raw_len < 0xFFFFU) ? (raw_len + 1U) : 0xFFFFU));
        return;
    }

    memcpy(payload, text, copy_len);
    payload[copy_len] = '\0';
    QWEN_TRACE("%s len=%u", (label != NULL) ? label : "text", (unsigned)copy_len);
    d_event_post(event_id, payload, (uint16_t)(copy_len + 1U));
}

/**
 * @brief 以值载荷异步投递服务错误。
 * @param[in] code 错误码。
 */
void qwen_post_error_event(int32_t code)
{
    d_event_post(EVT_QWEN_ERROR, &code, sizeof(code));
}

/**
 * @brief 借用 MMI 事件诊断名称。
 * @param[in] event MMI 事件编号。
 * @return 静态名称，未列值返回 UNKNOWN。
 */
const char *qwen_mmi_event_name(uint32_t event)
{
    switch (event) {
    case C_MMI_EVENT_USER_CONFIG:
        return "USER_CONFIG";
    case C_MMI_EVENT_DATA_INIT:
        return "DATA_INIT";
    case C_MMI_EVENT_SPEECH_READY:
        return "SPEECH_READY";
    case C_MMI_EVENT_SPEECH_PREPARE:
        return "SPEECH_PREPARE";
    case C_MMI_EVENT_SPEECH_START:
        return "SPEECH_START";
    case C_MMI_EVENT_SPEECH_INTERRUPT:
        return "SPEECH_INTERRUPT";
    case C_MMI_EVENT_ASR_START:
        return "ASR_START";
    case C_MMI_EVENT_ASR_INCOMPLETE:
        return "ASR_INCOMPLETE";
    case C_MMI_EVENT_ASR_COMPLETE:
        return "ASR_COMPLETE";
    case C_MMI_EVENT_ASR_END:
        return "ASR_END";
    case C_MMI_EVENT_LLM_INCOMPLETE:
        return "LLM_INCOMPLETE";
    case C_MMI_EVENT_LLM_COMPLETE:
        return "LLM_COMPLETE";
    case C_MMI_EVENT_TTS_START:
        return "TTS_START";
    case C_MMI_EVENT_TTS_END:
        return "TTS_END";
    case C_MMI_EVENT_DATA_DEINIT:
        return "DATA_DEINIT";
    case C_MMI_EVENT_HEARTBEAT:
        return "HEARTBEAT";
    case C_MMI_EVENT_ERROR:
        return "ERROR";
    default:
        return "UNKNOWN";
    }
}

/** @brief 名称和说明仅输出完全匹配的公开常量，未知字段统一遮蔽。 */
static const char *qwen_error_label(const char *source)
{
    static const char *const labels[] = {
        "InvalidParameter", "InvalidRequest", "InvalidInput", "InvalidAudio", "InvalidAudioFormat",
        "InvalidApiKey", "Unauthorized", "AccessDenied", "Forbidden", "Throttling",
        "RequestTimeout", "Timeout", "AudioTimeout", "NoSpeech", "BadRequest",
        "AudioTooFast", "InvalidAudioData", "InvalidAudioRate", "AudioNotReceived",
        "InvalidState", "InvalidTask", "InvalidTaskId", "TaskFailed", "RequestThrottled",
        "InternalError", "InternalServerError", "ServiceUnavailable", "TooManyRequests",
        "Invalid parameter", "Invalid request", "Invalid audio format", "Bad request",
        "Request timeout", "Audio timeout", "No speech detected", "Rate limit exceeded",
        "Invalid audio data", "Invalid audio rate", "Audio sent too fast", "Task failed",
        "Internal server error", "Service unavailable", "Too many requests"
    };
    if (source == NULL || *source == 0) return "none";
    for (size_t j = 0U; j < sizeof(labels) / sizeof(labels[0]); ++j) {
        if (strcmp(source, labels[j]) == 0) return labels[j];
    }
    return "redacted";
}

/** @brief 记录错误码与脱敏的名称、说明和会话身份，完整合同见 qwen_service_internal.h。 */
void qwen_log_mmi_error(const void *param, uint32_t generation, uint32_t round)
{
    const c_mmi_err_info_t *error = param;
    if (!error) {
        LOGE(TAG, "SDK error code=none name=none msg=none gen=%u round=%u",
             (unsigned)generation, (unsigned)round);
        return;
    }
    LOGE(TAG, "SDK error code=%d name=%s msg=%s gen=%u round=%u", (int)error->code,
         qwen_error_label(error->name),
         qwen_error_label(error->msg), (unsigned)generation, (unsigned)round);
}

/**
 * @brief 借用 WiFi、NTP 与 WSS 总线事件名称。
 * @param[in] event 服务事件编号。
 * @return 静态事件名或 UNKNOWN。
 */
const char *qwen_service_event_name(uint32_t event)
{
    switch (event) {
    case EVT_WIFI_CONNECTED:
        return "WIFI_CONNECTED";
    case EVT_WIFI_DISCONNECTED:
        return "WIFI_DISCONNECTED";
    case EVT_NTP_SYNCED:
        return "NTP_SYNCED";
    case EVT_QWEN_WSS_DISCONNECTED:
        return "QWEN_WSS_DISCONNECTED";
    default:
        return "UNKNOWN";
    }
}

/**
 * @brief 识别未知域中固定 change 兼容命令。
 * @param[in] msg 可空命令值对象。
 * @return 匹配返回 1，否则为 0。
 */
uint8_t qwen_cmd_is_general_change(const qwen_cmd_msg_t *msg)
{
    if (msg == NULL) {
        return 0U;
    }

    if (msg->domain != QWEN_CMD_DOMAIN_UNKNOWN) {
        return 0U;
    }

    return (strcmp(msg->text, QWEN_CMD_CHANGE_TEXT) == 0) ? 1U : 0U;
}

#endif /* D_FEATURE_QWEN */

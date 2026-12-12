/** @file qwen_audio.c @brief 录音与播放双生产任务的静态缓冲、节拍和共享音频交接。 */
#include "config/app_config.h"

#if D_FEATURE_QWEN

#include "qwen_audio.h"
#include "modules/services/audio/d_audio_stop_ticket.h"
#include "modules/services/audio/d_audio_shared_stop.h"
#include "audio_input.h"
#include "framework/d_event_bus.h"
#include "framework/d_log.h"
#include "os/os_api.h"
#include "sys_common.h"
#include "server/audio_server.h"
#include "server/server_core.h"
#include "generic/circular_buf.h"
#include "qwen_sdk_audio_io.h"

#include <stdint.h>
#include <string.h>

#define TAG "QWEN_AUD"
#define QWEN_AUDIO_TASK_PRIO 11
#define QWEN_AUDIO_TASK_STACK (4U * 1024U)
#define QWEN_AUDIO_PLAYER_TASK_PRIO 11
#define QWEN_AUDIO_PLAYER_TASK_STACK (4U * 1024U)
#define QWEN_AUDIO_CMD_START_RECORDER 1U
#define QWEN_AUDIO_CMD_STOP_RECORDER 2U
#define QWEN_AUDIO_CMD_START_PLAYER 4U
#define QWEN_AUDIO_CMD_STOP_PLAYER 5U
#define QWEN_AUDIO_CMD_FINISH_PLAYER 6U
#define QWEN_AUDIO_CMD_EXIT 7U
#define QWEN_AUDIO_CMD_PREPARE_RECORDER 8U
#define QWEN_AUDIO_CMD_STOP_RECORDER_ACK 9U
#define QWEN_AUDIO_CMD_STOP_PLAYER_ACK 10U
#define QWEN_AUDIO_CMD_START_CUE_PLAYER 11U
#define QWEN_AUDIO_CMD_ARM_RECORDER 12U
#define QWEN_AUDIO_CMD_RECORDER_RELEASE 13U
#define QWEN_AUDIO_STOP_RETRY_MS 50U
#define QWEN_AUDIO_STOP_CONFIRM_MS 200U
#define QWEN_AUDIO_REC_CHUNK 1280U
/* 共享编码器固定为 32 kbps、60 ms 单声道 CBR。上行帧长独立于播放器配置。 */
#define QWEN_AUDIO_OPUS_FRAME 240U
#define QWEN_AUDIO_PREROLL_LIMIT (50U * QWEN_AUDIO_OPUS_FRAME)
#define QWEN_AUDIO_SEND_BUDGET 3U
#define QWEN_AUDIO_WRITE_RETRY_LIMIT 32U
#define QWEN_AUDIO_WRITE_TIMEOUT_MS 800U
#define QWEN_AUDIO_ARM_WAIT_MS 2000U
#define QWEN_AUDIO_REC_PREBUF_SIZE (32U * 1024U)
#define QWEN_AUDIO_PLAYER_OUTPUT_BUF_SIZE (2U * 1024U)
#define QWEN_AUDIO_PLAYER_PUMP_CHUNK (2U * 1024U)
#define QWEN_AUDIO_PLAYER_CBUF_SIZE (1024U * 1024U)
#if (D_QWEN_DS_AUDIO_FORMAT == D_QWEN_AUDIO_FORMAT_RAW_OPUS)
/* 预存六个 60 ms 包吸收起播抖动，不必等待 TTS_END。 */
#define QWEN_AUDIO_PLAYER_START_THRESHOLD (D_QWEN_DS_OPUS_PKT_LEN * 6U)
#define QWEN_AUDIO_PLAYER_CUE_START_THRESHOLD (D_QWEN_DS_OPUS_PKT_LEN * 24U)
#define QWEN_AUDIO_PLAYER_FEED_CHUNK D_QWEN_DS_OPUS_PKT_LEN
#define QWEN_AUDIO_PLAYER_FEED_INTERVAL_MS D_QWEN_DS_OPUS_FRAME_MS
#define QWEN_AUDIO_PLAYER_TAIL_DRAIN_MS 600U
#define QWEN_AUDIO_PLAYER_FORMAT_NAME "raw_opus"
#else
#define QWEN_AUDIO_PLAYER_START_THRESHOLD 7200U
#define QWEN_AUDIO_PLAYER_CUE_START_THRESHOLD QWEN_AUDIO_PLAYER_START_THRESHOLD
#define QWEN_AUDIO_PLAYER_FEED_CHUNK 320U
#define QWEN_AUDIO_PLAYER_FEED_INTERVAL_MS 20U
#define QWEN_AUDIO_PLAYER_TAIL_DRAIN_MS 300U
#define QWEN_AUDIO_PLAYER_FORMAT_NAME "pcm"
#endif
#define QWEN_AUDIO_PLAYER_WAIT_MS 10U
#define QWEN_AUDIO_PLAYER_CUE_MAX_WAIT_MS 1500U
#define QWEN_AUDIO_SWITCH_WAIT_TICKS 30U
#define QWEN_AUDIO_READY_CUE_WARMUP_TICKS 180U
#define QWEN_AUDIO_PLAYER_COLD_WARMUP_MS 120U
#define QWEN_AUDIO_PLAYER_CHANNEL 1U
#define QWEN_AUDIO_STATS_INTERVAL_MS 1000U
#define QWEN_AUDIO_RECORDER_READY_WAIT_TICKS 300U
#ifdef D_QWEN_PLAY_VOLUME
#define QWEN_AUDIO_PLAY_VOLUME D_QWEN_PLAY_VOLUME
#else
#define QWEN_AUDIO_PLAY_VOLUME 80U
#endif
#define QWEN_AUDIO_VOLUME_MIN 0U
#define QWEN_AUDIO_VOLUME_MAX 100U

bool is_audio_play_open(void);
bool is_audio_play_stop_pending(void);

#ifdef D_QWEN_TRACE_ENABLE
#define QWEN_TRACE(fmt, ...) LOGD(TAG, fmt, ##__VA_ARGS__)
#else
#define QWEN_TRACE(fmt, ...) do { } while (0)
#endif

typedef enum {
    QWEN_AUDIO_RECORDER_IDLE = 0,
    QWEN_AUDIO_RECORDER_PREPARING,
    QWEN_AUDIO_RECORDER_PREBUFFERING,
    QWEN_AUDIO_RECORDER_FEEDING,
    QWEN_AUDIO_RECORDER_STOPPING,
    QWEN_AUDIO_RECORDER_ARMED,
} qwen_audio_recorder_state_e;

typedef struct {
    uint8_t is_initialized;
    uint8_t exit_req;
    qwen_audio_recorder_state_e recorder_state;
    volatile uint8_t recorder_stop_requested;
    uint8_t stop_retry_pending;    /**< 仅录音任务推进，生产者确认后禁止再次投递普通停止。 */
    uint32_t stop_started_ms;      /**< 首次请求停止的单调时刻，重投不重置总期限。 */
    uint32_t stop_last_ms;         /**< 最近一次普通停止请求，防止调度迟到后密集补发。 */
    uint32_t recorder_stop_ack;    /**< 录音任务封闭生产时取得的停止序号，零表示尚未封闭。 */
    volatile uint32_t recorder_confirmed; /**< 生命周期任务发布的共享停止成功序号，通过录音队列交付。 */
    uint8_t player_running;
    uint8_t player_feed_enabled;
    uint8_t player_decoder_started;
    uint8_t player_stream_ended;
    uint8_t player_end_notice_pending;
    uint8_t recorder_first_packet_logged;
    uint8_t recorder_capture_first_packet_logged;
    uint32_t feeding_ticket;       /**< 录音任务独占，从预录预留或普通启动持有到停止。 */
    uint32_t arm_ms;               /**< 开始等待提示音和麦克风交接的时刻。 */
    uint32_t prebuffer_ms;         /**< 确认麦克风打开后开始计算三秒窗口。 */
    uint32_t short_since_ms;       /**< 当前帧首次发生短写的时刻。 */
    uint32_t short_writes;         /**< 本采集周期发生的短写次数。 */
    uint32_t retry_writes;         /**< 实际重试调用次数，含最终完成的重试。 */
    uint16_t opus_remaining;       /**< 暂存帧中尚未被 SDK 接收的字节数。 */
    uint8_t short_count;           /**< 当前帧已发生的短写次数。 */
    uint8_t preroll;               /**< 仅由有效唤醒命令设置，普通启动和 PTT 为零。 */
    uint8_t history_pending;       /**< 首次进入正式上行后尚未完成历史帧汇总。 */
    uint32_t recorder_cycle;       /**< 录音任务的采集周期编号，独立于会话和播放代次。 */
    uint32_t recorder_prepare_ms;  /**< 本周期进入 PREPARING 的单调毫秒。 */
    uint8_t player_first_packet_logged;
    uint8_t player_cue_profile;
    uint8_t player_has_data;
    uint32_t player_first_data_ms;
#if D_QWEN_WSS_DIAG_ENABLE
    uint8_t player_sdk_first_logged;
    uint32_t player_last_sdk_data_ms;
    uint32_t player_sdk_gaps;
#endif
    uint8_t player_cold_warmup_done;
    int task_pid;
    int player_task_pid;
    OS_QUEUE msg_q;
    OS_QUEUE player_msg_q;
    struct server *dec_server;
    cbuffer_t recorder_pre_cbuf;
    cbuffer_t player_cbuf;
    uint8_t recorder_buf[QWEN_AUDIO_REC_CHUNK];
    uint8_t recorder_pre_cbuf_mem[QWEN_AUDIO_REC_PREBUF_SIZE];
    uint8_t player_buf[QWEN_AUDIO_PLAYER_PUMP_CHUNK];
    uint8_t player_cbuf_mem[QWEN_AUDIO_PLAYER_CBUF_SIZE];
    uint32_t recorder_bytes;
    uint32_t recorder_pre_bytes;
    uint32_t recorder_drop_bytes;
    uint32_t player_bytes;
    uint32_t recorder_empty_reads;
    uint32_t player_empty_reads;
    uint32_t player_full_writes;
    uint32_t last_stats_ms;
    uint32_t player_last_pump_ms;
    uint32_t player_last_progress_ms;
    uint32_t player_tail_deadline_ms;
    uint32_t player_warmup_deadline_ms;
    uint8_t player_volume_percent;
    uint8_t player_restore_volume_percent;
    uint8_t is_player_muted;
} qwen_audio_context_t;

static qwen_audio_context_t s_qwen_audio;
static uint8_t (*s_audio_admitted)(void);
static uint8_t (*s_capture_current)(uint32_t);
static uint8_t (*s_capture_complete)(uint32_t, d_err_t);
#if D_QWEN_WAKEUP_PREROLL_ENABLE
static d_err_t (*s_handoff_step)(uint32_t, uint32_t *);
static qwen_preroll_action_e (*s_preroll_advance)(uint32_t, uint8_t, uint32_t);

/** @brief 启动录音任务前绑定非阻塞预录端口，完整合同见 qwen_audio.h。 */
void qwen_audio_bind_preroll(d_err_t (*handoff_step)(uint32_t, uint32_t *),
                             qwen_preroll_action_e (*advance)(uint32_t, uint8_t, uint32_t))
{
    s_handoff_step = handoff_step;
    s_preroll_advance = advance;
}
#endif

/** @brief 创建音频任务前绑定采集所有者，完整合同见 qwen_audio.h。 */
void qwen_audio_bind_capture(uint8_t (*current)(uint32_t), uint8_t (*complete)(uint32_t, d_err_t))
{
    s_capture_current = current;
    s_capture_complete = complete;
}

/**
 * @brief 初始化前绑定硬件准备时复核的非阻塞准入探针；完整合同见 qwen_audio.h。
 */
void qwen_audio_bind_admission(uint8_t (*admitted)(void))
{
    s_audio_admitted = admitted;
}
static d_audio_stop_ticket_t s_recorder_stop;
static d_audio_stop_ticket_t s_player_stop;
static volatile uint32_t s_player_generation;
static void qwen_audio_finish_player_inner(void);
static void qwen_audio_stop_player_inner(void);
static d_err_t qwen_audio_start_player_inner(void);
static d_err_t qwen_audio_prepare_recorder_inner(void);
static void qwen_audio_stop_recorder_inner(void);
static d_err_t qwen_audio_post_recorder_cmd(uint32_t cmd);
static void qwen_audio_post_player_cmd(uint32_t cmd);
static void qwen_audio_wait_player_idle(uint32_t wait_ticks);
static d_err_t qwen_audio_wait_recorder_idle(uint32_t wait_ticks);
static void qwen_audio_wait_player_ready(uint32_t wait_ticks);
static d_err_t qwen_audio_wait_recorder_ready(uint32_t wait_ticks);
static d_err_t qwen_audio_wait_recorder_hw_ready(uint32_t wait_ticks);

/**
 * @brief 借用录音阶段诊断名称。
 * @param[in] recorder_state 录音阶段。
 * @return 静态阶段名称，未知值返回 UNKNOWN。
 */
static const char *qwen_audio_recorder_state_name(qwen_audio_recorder_state_e recorder_state)
{
    switch (recorder_state) {
    case QWEN_AUDIO_RECORDER_IDLE:
        return "IDLE";
    case QWEN_AUDIO_RECORDER_ARMED:
        return "ARMED";
    case QWEN_AUDIO_RECORDER_PREPARING:
        return "PREPARING";
    case QWEN_AUDIO_RECORDER_PREBUFFERING:
        return "PREBUFFERING";
    case QWEN_AUDIO_RECORDER_FEEDING:
        return "FEEDING";
    case QWEN_AUDIO_RECORDER_STOPPING:
        return "STOPPING";
    default:
        return "UNKNOWN";
    }
}

/**
 * @brief 录音阶段变化时保存并记录转移原因。
 * @param[in] recorder_state 目标阶段。
 * @param[in] reason 可空原因字符串。
 */
static void qwen_audio_set_recorder_state(qwen_audio_recorder_state_e recorder_state, const char *reason)
{
    qwen_audio_recorder_state_e old_state;

    if (s_qwen_audio.recorder_state == recorder_state) {
        return;
    }

    old_state = s_qwen_audio.recorder_state;
    s_qwen_audio.recorder_state = recorder_state;
    if (recorder_state == QWEN_AUDIO_RECORDER_PREPARING) {
        s_qwen_audio.recorder_cycle++;
        s_qwen_audio.recorder_prepare_ms = (uint32_t)timer_get_ms();
    } else if (recorder_state == QWEN_AUDIO_RECORDER_FEEDING) {
        uint32_t now_ms = (uint32_t)timer_get_ms();
        LOGI(TAG, "recorder started cache=%u T12 rec_gen=%u t_ms=%u prepare_to_feeding_ms=%u",
             (unsigned)cbuf_get_data_size(&s_qwen_audio.recorder_pre_cbuf),
             (unsigned)s_qwen_audio.recorder_cycle, (unsigned)now_ms,
             (unsigned)(now_ms - s_qwen_audio.recorder_prepare_ms));
    }
    LOGI(TAG, "recorder state %s -> %s reason=%s",
         qwen_audio_recorder_state_name(old_state),
         qwen_audio_recorder_state_name(recorder_state),
         (reason != NULL) ? reason : "unknown");
}

/**
 * @brief 判断录音任务是否需要周期推进交接、硬件准备、预缓冲或上行。
 * @return 有采集工作时返回非零。STOPPING 只允许推进有期限的停止重投。
 */
static uint8_t qwen_audio_recorder_is_active(void)
{
    return (s_qwen_audio.recorder_state != QWEN_AUDIO_RECORDER_IDLE) &&
           (s_qwen_audio.recorder_state != QWEN_AUDIO_RECORDER_STOPPING);
}

/**
 * @brief 在录音任务核对本地锁存和已签发的完整停止请求。
 * @return 停止命令尚未入队、等待共享确认或尚未消费释放命令时均禁止打开。
 */
static uint8_t qwen_audio_recorder_blocked(void)
{
    return s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_STOPPING ||
           s_recorder_stop.requested != s_qwen_audio.recorder_confirmed;
}

/**
 * @brief 检查没有停止请求且录音阶段为 FEEDING。
 * @return 允许向 SDK 送数据时返回 1。
 */
static uint8_t qwen_audio_recorder_can_feed_sdk(void)
{
    if (s_qwen_audio.recorder_stop_requested != 0U) {
        return 0U;
    }

    return (s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_FEEDING) ? 1U : 0U;
}

/**
 * @brief 记录当前播放器进展的单调毫秒时刻。
 */
static void qwen_audio_mark_player_progress(void)
{
    s_qwen_audio.player_last_progress_ms = (uint32_t)timer_get_ms();
}

/**
 * @brief 检查录音是否已进入预缓冲或喂数据阶段。
 * @return 已准备返回非零。
 */
static uint8_t qwen_audio_recorder_is_ready(void)
{
    return (s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_PREBUFFERING) ||
           (s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_FEEDING);
}

/**
 * @brief 把无符号音量限制到最大 100。
 * @param[in] volume_percent 请求百分比。
 * @return 截断后的百分比。
 */
static uint8_t qwen_audio_clamp_volume(uint8_t volume_percent)
{
    if (volume_percent > QWEN_AUDIO_VOLUME_MAX) {
        return QWEN_AUDIO_VOLUME_MAX;
    }

    return volume_percent;
}

/**
 * @brief 仅在没有底层停止在途时接受播放已打开视图。
 * @return 可视为已打开返回 1，否则为 0。
 */
static uint8_t qwen_audio_player_hw_open(void)
{
    if (is_audio_play_stop_pending() != 0) {
        return 0U;
    }

    return (is_audio_play_open() != 0) ? 1U : 0U;
}

/**
 * @brief 按当前 PCM 或固定 Opus 包长估算累计播放时长。
 * @param[in] player_bytes 累计已送到底层的字节数。
 * @return 估算毫秒数。
 */
static uint32_t qwen_audio_calc_player_ms(uint32_t player_bytes)
{
#if (D_QWEN_DS_AUDIO_FORMAT == D_QWEN_AUDIO_FORMAT_RAW_OPUS)
    return (uint32_t)(((uint64_t)player_bytes * D_QWEN_DS_OPUS_FRAME_MS) / D_QWEN_DS_OPUS_PKT_LEN);
#else
    return (uint32_t)(((uint64_t)player_bytes * 1000U) / (D_QWEN_DS_SAMPLE_RATE * 2U * QWEN_AUDIO_PLAYER_CHANNEL));
#endif
}

#if D_QWEN_US_AUDIO_FORMAT != D_QWEN_AUDIO_FORMAT_RAW_OPUS
/**
 * @brief 向 MMI 写入录音并累计实际接收字节。
 * @param[in] recorder_data 本次借用录音缓冲。
 * @param[in] data_len 输入字节数。
 * @note 短写只记录诊断，当前不自动重发未接收尾部。
 */
static void qwen_audio_write_recorder_sdk(uint8_t *recorder_data, uint32_t data_len)
{
    uint32_t write_len;

    if ((recorder_data == NULL) || (data_len == 0U)) {
        return;
    }

    write_len = c_mmi_put_recorder_data(recorder_data, data_len);
    s_qwen_audio.recorder_bytes += write_len;
    if (s_qwen_audio.recorder_first_packet_logged == 0U && write_len == data_len) {
        s_qwen_audio.recorder_first_packet_logged = 1U;
        LOGI(TAG, "recorder first packet=%u T13 rec_gen=%u t_ms=%u", (unsigned)write_len,
             (unsigned)s_qwen_audio.recorder_cycle, (unsigned)timer_get_ms());
    }
    if (write_len != data_len) {
        LOGW(TAG, "recorder write short: in=%u out=%u", (unsigned)data_len, (unsigned)write_len);
    }
}

/**
 * @brief 有界缓存启动前录音，溢出时保留最新输入并累计丢弃。
 * @param[in] recorder_data 本次输入录音。
 * @param[in] data_len 字节数。
 */
static void qwen_audio_write_recorder_prebuffer(uint8_t *recorder_data, uint32_t data_len)
{
    uint32_t cache_len;
    uint32_t write_len;
    uint8_t *write_data;

    if ((recorder_data == NULL) || (data_len == 0U)) {
        return;
    }

    write_len = data_len;
    write_data = recorder_data;
    if (write_len > QWEN_AUDIO_REC_PREBUF_SIZE) {
        s_qwen_audio.recorder_drop_bytes += write_len - QWEN_AUDIO_REC_PREBUF_SIZE;
        write_data = &recorder_data[write_len - QWEN_AUDIO_REC_PREBUF_SIZE];
        write_len = QWEN_AUDIO_REC_PREBUF_SIZE;
    }

    cache_len = cbuf_get_data_size(&s_qwen_audio.recorder_pre_cbuf);
    if ((cache_len + write_len) > QWEN_AUDIO_REC_PREBUF_SIZE) {
        s_qwen_audio.recorder_drop_bytes += cache_len;
        cbuf_clear(&s_qwen_audio.recorder_pre_cbuf);
    }

    if (cbuf_write(&s_qwen_audio.recorder_pre_cbuf, write_data, write_len) == write_len) {
        s_qwen_audio.recorder_pre_bytes += write_len;
    } else {
        s_qwen_audio.recorder_drop_bytes += write_len;
        cbuf_clear(&s_qwen_audio.recorder_pre_cbuf);
    }
}

/**
 * @brief 按固定块读出预缓冲并向 SDK 送入，直到缓存为空。
 */
static void qwen_audio_flush_recorder_prebuffer(void)
{
    uint32_t cache_len;
    uint32_t read_len;

    cache_len = cbuf_get_data_size(&s_qwen_audio.recorder_pre_cbuf);
    if (cache_len == 0U) {
        return;
    }

    LOGI(TAG, "recorder feed cache=%u drop=%u",
         (unsigned)cache_len,
         (unsigned)s_qwen_audio.recorder_drop_bytes);
    while (cache_len > 0U) {
        read_len = cache_len;
        if (read_len > sizeof(s_qwen_audio.recorder_buf)) {
            read_len = sizeof(s_qwen_audio.recorder_buf);
        }
        read_len = cbuf_read(&s_qwen_audio.recorder_pre_cbuf, s_qwen_audio.recorder_buf, read_len);
        if (read_len == 0U) {
            break;
        }
        qwen_audio_write_recorder_sdk(s_qwen_audio.recorder_buf, read_len);
        cache_len = cbuf_get_data_size(&s_qwen_audio.recorder_pre_cbuf);
    }
}

#endif

/**
 * @brief 活动期间至多约每秒记录音频收发计数。
 */
static void qwen_audio_log_stats_if_needed(void)
{
    uint32_t now_ms;

    if ((s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_IDLE) && (s_qwen_audio.player_running == 0U)) {
        return;
    }

    now_ms = timer_get_ms();
    if ((s_qwen_audio.last_stats_ms != 0U) &&
        ((uint32_t)(now_ms - s_qwen_audio.last_stats_ms) < QWEN_AUDIO_STATS_INTERVAL_MS)) {
        return;
    }

    s_qwen_audio.last_stats_ms = now_ms;
    QWEN_TRACE("stats rec_state=%s play_run=%u rec_bytes=%u rec_pre=%u rec_drop=%u play_bytes=%u rec_empty=%u play_empty=%u play_full=%u",
               qwen_audio_recorder_state_name(s_qwen_audio.recorder_state),
               (unsigned)s_qwen_audio.player_running,
               (unsigned)s_qwen_audio.recorder_bytes,
               (unsigned)cbuf_get_data_size(&s_qwen_audio.recorder_pre_cbuf),
               (unsigned)s_qwen_audio.recorder_drop_bytes,
               (unsigned)s_qwen_audio.player_bytes,
               (unsigned)s_qwen_audio.recorder_empty_reads,
               (unsigned)s_qwen_audio.player_empty_reads,
               (unsigned)s_qwen_audio.player_full_writes);
}

/**
 * @brief 标记当前下行流结束，后续仍按本地缓存和尾部期限排空。
 */
static void qwen_audio_finish_player_inner(void)
{
    if (s_qwen_audio.player_running == 0U) {
        return;
    }

    s_qwen_audio.player_stream_ended = 1U;
    s_qwen_audio.player_tail_deadline_ms = 0U;
    qwen_audio_mark_player_progress();
    LOGI(TAG, "player stream end");
}

/**
 * @brief 停止本地播放器生产并提交共享播放停止。
 * @note 推进播放器代次并清缓冲；实际底层 STOP 仍需共享屏障确认。
 */
static void qwen_audio_stop_player_inner(void)
{
    uint8_t player_open;

    s_qwen_audio.player_end_notice_pending = 0U;
    s_player_generation++;
    player_open = qwen_audio_player_hw_open();
    if ((s_qwen_audio.player_running == 0U) && (player_open == 0U)) {
        return;
    }

    s_qwen_audio.player_running = 0U;
    s_qwen_audio.player_feed_enabled = 0U;
    s_qwen_audio.player_decoder_started = 0U;
    s_qwen_audio.player_stream_ended = 0U;
    s_qwen_audio.player_last_pump_ms = 0U;
    s_qwen_audio.player_last_progress_ms = 0U;
    s_qwen_audio.player_tail_deadline_ms = 0U;
    s_qwen_audio.player_warmup_deadline_ms = 0U;
    s_qwen_audio.player_cue_profile = 0U;
    s_qwen_audio.player_has_data = 0U;
    s_qwen_audio.player_first_data_ms = 0U;
    cbuf_clear(&s_qwen_audio.player_cbuf);
    if (player_open != 0U) {
        _device_rbuf_clear();
        _device_net_audio_play(false);
    }
    LOGI(TAG, "player stopped");
}

/**
 * @brief 复核准入并按对话模式交接录音，初始化下行缓冲与硬件播放。
 * @return 准备成功或已经运行返回 D_OK；准入被撤销返回 D_ERR_BUSY；录音交接等待失败返回 D_ERR_TIMEOUT。
 * @note 阻塞交接后重新检查准入，硬件启动完成另由底层视图观察。
 */
static d_err_t qwen_audio_start_player_inner(void)
{
    uint8_t player_open;

    if (s_audio_admitted != NULL && !s_audio_admitted()) return D_ERR_BUSY;

    if (s_qwen_audio.player_running != 0U) {
        return D_OK;
    }
    s_qwen_audio.player_end_notice_pending = 0U;
    s_player_generation++;

#if (D_QWEN_DIALOG_MODE == D_QWEN_DIALOG_MODE_PUSH2TALK)
    if (s_qwen_audio.recorder_state != QWEN_AUDIO_RECORDER_IDLE) {
        qwen_audio_stop_recorder();
        if (qwen_audio_wait_recorder_idle(QWEN_AUDIO_SWITCH_WAIT_TICKS) != D_OK) {
            return D_ERR_TIMEOUT;
        }
    }
#endif

    /* 录音交接可能阻塞，期间占用可撤销准入，因此再次检查。 */
    if (s_audio_admitted != NULL && !s_audio_admitted()) return D_ERR_BUSY;

#if (D_QWEN_DIALOG_MODE == D_QWEN_DIALOG_MODE_DUPLEX)
    if (s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_IDLE) {
        audio_stream_init(D_QWEN_DS_SAMPLE_RATE, 16, 1);
    }
#else
    audio_stream_init(D_QWEN_DS_SAMPLE_RATE, 16, 1);
#endif
    player_open = qwen_audio_player_hw_open();
    if (player_open == 0U) {
        _device_net_audio_play(true);
    } else {
        _device_rbuf_clear();
    }

    cbuf_clear(&s_qwen_audio.player_cbuf);
    s_qwen_audio.player_running = 1U;
    s_qwen_audio.player_feed_enabled = 1U;
    s_qwen_audio.player_decoder_started = 0U;
    s_qwen_audio.player_stream_ended = 0U;
    s_qwen_audio.player_first_packet_logged = 0U;
    s_qwen_audio.player_cue_profile = 0U;
    s_qwen_audio.player_has_data = 0U;
    s_qwen_audio.player_first_data_ms = 0U;
#if D_QWEN_WSS_DIAG_ENABLE
    s_qwen_audio.player_sdk_first_logged = 0U;
    s_qwen_audio.player_last_sdk_data_ms = 0U;
    s_qwen_audio.player_sdk_gaps = 0U;
#endif
    s_qwen_audio.player_bytes = 0U;
    s_qwen_audio.player_empty_reads = 0U;
    s_qwen_audio.player_full_writes = 0U;
    s_qwen_audio.player_last_pump_ms = 0U;
    qwen_audio_mark_player_progress();
    s_qwen_audio.player_tail_deadline_ms = 0U;
    s_qwen_audio.player_warmup_deadline_ms = 0U;
    if ((player_open == 0U) && (s_qwen_audio.player_cold_warmup_done == 0U)) {
        s_qwen_audio.player_warmup_deadline_ms = timer_get_ms() + QWEN_AUDIO_PLAYER_COLD_WARMUP_MS;
    }
    LOGI(TAG, "player start req open=%u fmt=%s sr=%u cbuf=%u start=%u feed=%u/%u",
         (unsigned)player_open,
         QWEN_AUDIO_PLAYER_FORMAT_NAME,
         (unsigned)D_QWEN_DS_SAMPLE_RATE,
         (unsigned)QWEN_AUDIO_PLAYER_CBUF_SIZE,
         (unsigned)QWEN_AUDIO_PLAYER_START_THRESHOLD,
         (unsigned)QWEN_AUDIO_PLAYER_FEED_CHUNK,
         (unsigned)QWEN_AUDIO_PLAYER_FEED_INTERVAL_MS);
    return D_OK;
}

/**
 * @brief 复核准入后准备采集与预缓冲，按按键对讲模式停止旧播放。
 * @return 准备完成返回 D_OK；准入冲突返回 D_ERR_BUSY；硬件未就绪返回 D_ERR_TIMEOUT。
 * @note 硬件期限失败会提交停止，不代表该 STOP 已确认。
 */
static d_err_t qwen_audio_prepare_recorder_inner(void)
{
    uint8_t should_stop_player;
    d_err_t result;

    if (qwen_audio_recorder_blocked()) return D_ERR_BUSY;
    if (s_audio_admitted != NULL && !s_audio_admitted()) return D_ERR_BUSY;

    if (s_qwen_audio.recorder_state != QWEN_AUDIO_RECORDER_IDLE &&
        s_qwen_audio.recorder_state != QWEN_AUDIO_RECORDER_ARMED) {
        return D_OK;
    }

    s_qwen_audio.recorder_stop_requested = 0U;
    /* 共享 STOP 异步执行，旧周期的打开标记不能充当本次 OPEN 确认。 */
    for (uint32_t tick = 0U; is_audio_record_open(); ++tick) {
        if (tick >= QWEN_AUDIO_RECORDER_READY_WAIT_TICKS) return D_ERR_TIMEOUT;
        os_time_dly(1);
        if (s_qwen_audio.recorder_stop_requested ||
            (s_qwen_audio.preroll && !s_capture_current(s_qwen_audio.feeding_ticket)) ||
            (s_audio_admitted && !s_audio_admitted())) return D_ERR_BUSY;
    }
    qwen_audio_set_recorder_state(QWEN_AUDIO_RECORDER_PREPARING, "prepare");
    should_stop_player = 0U;
#if (D_QWEN_DIALOG_MODE == D_QWEN_DIALOG_MODE_PUSH2TALK)
    if ((s_qwen_audio.player_running != 0U) ||
        (s_qwen_audio.player_stream_ended != 0U) ||
        (qwen_audio_player_hw_open() != 0U)) {
        should_stop_player = 1U;
        s_qwen_audio.player_running = 0U;
        s_qwen_audio.player_feed_enabled = 0U;
        s_qwen_audio.player_decoder_started = 0U;
        s_qwen_audio.player_stream_ended = 0U;
        s_qwen_audio.player_last_pump_ms = 0U;
        s_qwen_audio.player_last_progress_ms = 0U;
        s_qwen_audio.player_tail_deadline_ms = 0U;
        cbuf_clear(&s_qwen_audio.player_cbuf);
        _device_rbuf_clear();
    }
#endif

    audio_stream_init(D_QWEN_US_SAMPLE_RATE, 16, 1);
    _device_wbuf_clear();
    cbuf_clear(&s_qwen_audio.recorder_pre_cbuf);
    s_qwen_audio.recorder_first_packet_logged = 0U;
    s_qwen_audio.recorder_capture_first_packet_logged = 0U;
    s_qwen_audio.recorder_bytes = 0U;
    s_qwen_audio.recorder_pre_bytes = 0U;
    s_qwen_audio.recorder_drop_bytes = 0U;
    s_qwen_audio.recorder_empty_reads = 0U;
    s_qwen_audio.opus_remaining = 0U;
    s_qwen_audio.short_count = 0U;
    s_qwen_audio.short_writes = s_qwen_audio.retry_writes = 0U;
    s_qwen_audio.history_pending = 0U;
    _device_net_audio_recorder(true);
    result = qwen_audio_wait_recorder_hw_ready(QWEN_AUDIO_RECORDER_READY_WAIT_TICKS);
    if (result != D_OK) {
        qwen_audio_stop_recorder_inner();
        if (should_stop_player != 0U) {
            _device_net_audio_play(false);
        }
        LOGW(TAG, "recorder prepare %s rc=%d", result == D_ERR_BUSY ? "revoked" : "hw_ready_timeout", result);
        return result;
    }
    s_qwen_audio.prebuffer_ms = timer_get_ms();
    qwen_audio_set_recorder_state(QWEN_AUDIO_RECORDER_PREBUFFERING, "hw_ready");
    LOGI(TAG, "recorder prestart");
    if (should_stop_player != 0U) {
        _device_net_audio_play(false);
        LOGI(TAG, "player interrupted for recorder");
    }
    return D_OK;
}

/**
 * @brief 在录音任务内复核启动票据，确认本周期硬件已打开后才进入喂数阶段。
 * @param[in] ticket 随队列命令传递的启动票据。
 * @return D_OK 表示已进入 FEEDING，撤销、交接或硬件失败返回对应错误。
 */
static d_err_t qwen_audio_start_recorder_inner(uint32_t ticket)
{
    d_err_t result;

    if (qwen_audio_recorder_blocked()) return D_ERR_BUSY;
    if (s_capture_current && !s_capture_current(ticket)) return D_ERR_BUSY;
    /* 窗口到期后的正式开始可能先于下一次泵送，先销毁原票据留下的语音。 */
    if (s_qwen_audio.feeding_ticket && s_qwen_audio.feeding_ticket != ticket)
        qwen_audio_stop_recorder_inner();
    if (s_audio_admitted && !s_audio_admitted()) return D_ERR_BUSY;
    if (s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_IDLE) {
        result = qwen_audio_prepare_recorder_inner();
        if (result != D_OK) return result;
    }
    if (s_capture_current && !s_capture_current(ticket)) {
        qwen_audio_stop_recorder_inner();
        return D_ERR_BUSY;
    }
    if (s_qwen_audio.recorder_stop_requested || !qwen_audio_recorder_is_ready()) return D_ERR_BUSY;
    if (!is_audio_record_open()) return D_ERR_IO;

    s_qwen_audio.feeding_ticket = ticket;
    qwen_audio_set_recorder_state(QWEN_AUDIO_RECORDER_FEEDING, "start");
    return D_OK;
}

/**
 * @brief 录音任务撤销采集，清除历史帧和短写尾部，再提交普通停止请求。
 * @note 预录打开后撤销或受检交接时保留 STOPPING。按键对讲、正常上行结束等轻量停止沿用原交接。
 *       仅排队等待交接的 ARMED 尚未发起硬件打开。清理时的生产者确认也覆盖空闲录音任务。
 */
static void qwen_audio_stop_recorder_inner(void)
{
    const qwen_audio_recorder_state_e previous = s_qwen_audio.recorder_state;
    const uint8_t armed = previous == QWEN_AUDIO_RECORDER_ARMED;
    const uint8_t has_open_request = previous != QWEN_AUDIO_RECORDER_IDLE &&
        previous != QWEN_AUDIO_RECORDER_STOPPING && !armed;
    const uint8_t is_light_stop = previous == QWEN_AUDIO_RECORDER_FEEDING && s_qwen_audio.recorder_stop_requested;
    const uint8_t needs_barrier = qwen_audio_recorder_blocked() ||
        (has_open_request && s_qwen_audio.preroll && !is_light_stop);

    if (previous == QWEN_AUDIO_RECORDER_STOPPING && !s_qwen_audio.recorder_stop_ack) return;
    if ((s_qwen_audio.preroll && !armed) || s_qwen_audio.opus_remaining) {
        s_qwen_audio.recorder_drop_bytes += s_qwen_audio.opus_remaining +
            cbuf_get_data_size(&s_qwen_audio.recorder_pre_cbuf);
        LOGI(TAG, "recorder release ticket=%u pre=%u short=%u retries=%u drop=%u",
             (unsigned)s_qwen_audio.feeding_ticket, (unsigned)s_qwen_audio.recorder_pre_bytes,
             (unsigned)s_qwen_audio.short_writes, (unsigned)s_qwen_audio.retry_writes,
             (unsigned)s_qwen_audio.recorder_drop_bytes);
    }
    s_qwen_audio.feeding_ticket = 0U;
    s_qwen_audio.preroll = s_qwen_audio.history_pending = 0U;
    s_qwen_audio.opus_remaining = s_qwen_audio.short_count = 0U;
    s_qwen_audio.recorder_stop_requested = 0U;
    if (previous == QWEN_AUDIO_RECORDER_IDLE && !needs_barrier) return;
    qwen_audio_set_recorder_state(QWEN_AUDIO_RECORDER_STOPPING, "stop");
    cbuf_clear(&s_qwen_audio.recorder_pre_cbuf);
    /* 单一录音任务独占内存，清除逻辑指针之外的已读、未读和短写尾部。 */
    memset(s_qwen_audio.recorder_pre_cbuf_mem, 0, sizeof(s_qwen_audio.recorder_pre_cbuf_mem));
    memset(s_qwen_audio.recorder_buf, 0, sizeof(s_qwen_audio.recorder_buf));
    if (has_open_request) {
        s_qwen_audio.stop_started_ms = s_qwen_audio.stop_last_ms = timer_get_ms();
        _device_net_audio_recorder(false);
        _device_wbuf_clear();
        s_qwen_audio.stop_retry_pending = needs_barrier && !s_qwen_audio.recorder_stop_ack &&
                                          is_audio_record_open();
    }
    if (!needs_barrier) qwen_audio_set_recorder_state(QWEN_AUDIO_RECORDER_IDLE, "stopped");
    LOGI(TAG, "recorder stopped bytes=%u pre=%u drop=%u empty=%u",
         (unsigned)s_qwen_audio.recorder_bytes,
         (unsigned)s_qwen_audio.recorder_pre_bytes,
         (unsigned)s_qwen_audio.recorder_drop_bytes,
         (unsigned)s_qwen_audio.recorder_empty_reads);
}

/**
 * @brief 在录音任务内按单调时间有限重投，首次请求后最多追加三次。
 * @note 打开视图撤销或重投耗尽只结束轮询。共享停止结果仍由生命周期任务确认。
 */
static void qwen_audio_retry_recorder_stop(void)
{
    if (!s_qwen_audio.stop_retry_pending) return;
    if (!is_audio_record_open()) {
        s_qwen_audio.stop_retry_pending = 0U;
        return;
    }
    const uint32_t now = timer_get_ms();
    if ((uint32_t)(now - s_qwen_audio.stop_started_ms) >= QWEN_AUDIO_STOP_CONFIRM_MS) {
        s_qwen_audio.stop_retry_pending = 0U;
        LOGW(TAG, "recorder stop unconfirmed rec_gen=%u", (unsigned)s_qwen_audio.recorder_cycle);
        return;
    }
    if ((uint32_t)(now - s_qwen_audio.stop_last_ms) < QWEN_AUDIO_STOP_RETRY_MS) return;
    s_qwen_audio.stop_last_ms = now;
    _device_net_audio_recorder(false);
}

/**
 * @brief 封闭录音生产者，或消费共享停止成功后排在新采集命令之前的释放确认。
 * @param[in] cmd 停止确认或释放命令。
 * @note 录音任务独占本地阶段。服务任务只有收到下一轮生产者确认后才可覆盖回传序号。
 */
static void qwen_audio_recorder_barrier(uint32_t cmd)
{
    if (cmd == QWEN_AUDIO_CMD_STOP_RECORDER_ACK) {
        s_qwen_audio.stop_retry_pending = 0U;
        s_qwen_audio.recorder_stop_ack = s_recorder_stop.requested;
        qwen_audio_stop_recorder_inner();
        d_audio_stop_ticket_complete(&s_recorder_stop, s_qwen_audio.recorder_stop_ack);
    } else if (cmd == QWEN_AUDIO_CMD_RECORDER_RELEASE && s_qwen_audio.recorder_stop_ack &&
               s_qwen_audio.recorder_stop_ack == s_qwen_audio.recorder_confirmed) {
        s_qwen_audio.recorder_stop_ack = 0U;
        s_qwen_audio.recorder_stop_requested = 0U;
        qwen_audio_set_recorder_state(QWEN_AUDIO_RECORDER_IDLE, "shared_stop_confirmed");
    }
}

/**
 * @brief 有限等待本地播放器及硬件视图空闲，超时仅记录日志。
 * @param[in] wait_ticks 最多等待系统节拍数，每轮延时一拍。
 */
static void qwen_audio_wait_player_idle(uint32_t wait_ticks)
{
    uint32_t tick;

    for (tick = 0U; tick < wait_ticks; tick++) {
        if ((s_qwen_audio.player_running == 0U) && (qwen_audio_player_hw_open() == 0U)) {
            return;
        }
        os_time_dly(1);
    }

    LOGW(TAG, "wait player idle timeout: run=%u open=%u",
         (unsigned)s_qwen_audio.player_running,
         (unsigned)qwen_audio_player_hw_open());
}

/**
 * @brief 有限等待本地录音阶段回到 IDLE。
 * @param[in] wait_ticks 最多等待系统节拍数，每轮延时一拍。
 * @return 观察到空闲返回 D_OK，否则 D_ERR_TIMEOUT。
 */
static d_err_t qwen_audio_wait_recorder_idle(uint32_t wait_ticks)
{
    uint32_t tick;

    for (tick = 0U; tick < wait_ticks; tick++) {
        if (s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_IDLE) {
            return D_OK;
        }
        os_time_dly(1);
    }

    LOGW(TAG, "wait recorder idle timeout: state=%s",
         qwen_audio_recorder_state_name(s_qwen_audio.recorder_state));
    return D_ERR_TIMEOUT;
}

/**
 * @brief 有限等待播放器硬件打开视图，超时仅记录日志。
 * @param[in] wait_ticks 最多等待系统节拍数，每轮延时一拍。
 */
static void qwen_audio_wait_player_ready(uint32_t wait_ticks)
{
    uint32_t tick;

    for (tick = 0U; tick < wait_ticks; tick++) {
        if (qwen_audio_player_hw_open() != 0U) {
            return;
        }
        os_time_dly(1);
    }

    LOGW(TAG, "wait player ready timeout: run=%u open=%u",
         (unsigned)s_qwen_audio.player_running,
         (unsigned)qwen_audio_player_hw_open());
}

/**
 * @brief 有限等待本地录音进入可预缓冲或喂数据状态。
 * @param[in] wait_ticks 最多等待系统节拍数，每轮延时一拍。
 * @return 就绪返回 D_OK，否则 D_ERR_TIMEOUT。
 */
static d_err_t qwen_audio_wait_recorder_ready(uint32_t wait_ticks)
{
    uint32_t tick;

    for (tick = 0U; tick < wait_ticks; tick++) {
        if (qwen_audio_recorder_is_ready() != 0U) {
            return D_OK;
        }
        os_time_dly(1);
    }

    LOGW(TAG, "wait recorder ready timeout: state=%s hw=%u",
         qwen_audio_recorder_state_name(s_qwen_audio.recorder_state),
         (unsigned)is_audio_record_open());
    return D_ERR_TIMEOUT;
}

/**
 * @brief 有限等待共享底层录音打开视图。
 * @param[in] wait_ticks 最多等待系统节拍数，每轮延时一拍。
 * @return 确认打开返回 D_OK，预录停止、票据失效或同行撤销返回 D_ERR_BUSY，等待耗尽返回 D_ERR_TIMEOUT。
 */
static d_err_t qwen_audio_wait_recorder_hw_ready(uint32_t wait_ticks)
{
    uint32_t tick;

    for (tick = 0U; tick < wait_ticks; tick++) {
        if (s_qwen_audio.preroll && (s_qwen_audio.recorder_stop_requested ||
            !s_capture_current(s_qwen_audio.feeding_ticket) || !s_audio_admitted())) return D_ERR_BUSY;
        if (is_audio_record_open() != 0) {
            return D_OK;
        }
        os_time_dly(1);
    }

    return D_ERR_TIMEOUT;
}

/**
 * @brief 在录音任务内顺序执行准备、启停、生产者封闭及受检释放。
 * @param[in] cmd QWEN_AUDIO_CMD_* 命令。
 */
static void qwen_audio_handle_recorder_cmd(uint32_t cmd)
{
#if D_QWEN_WAKEUP_PREROLL_ENABLE
    if (cmd > 0x0fU && (cmd & 0x0fU) == QWEN_AUDIO_CMD_ARM_RECORDER) {
        uint32_t ticket = cmd >> 4U;
        if (!s_capture_current || !s_capture_current(ticket)) {
            /* 短暂抢占也必须结算原票，已撤销或换代的回调由服务层拒绝。 */
            if (s_capture_complete) s_capture_complete(ticket, D_ERR_BUSY);
            return;
        }
        if (qwen_audio_recorder_blocked() || s_qwen_audio.recorder_state != QWEN_AUDIO_RECORDER_IDLE) {
            if (s_qwen_audio.feeding_ticket != ticket) s_capture_complete(ticket, D_ERR_BUSY);
            return;
        }
        s_qwen_audio.recorder_stop_requested = 0U;
        s_qwen_audio.feeding_ticket = ticket;
        s_qwen_audio.preroll = 1U;
        s_qwen_audio.arm_ms = timer_get_ms();
        qwen_audio_set_recorder_state(QWEN_AUDIO_RECORDER_ARMED, "wakeup");
        LOGI(TAG, "ARMED ticket=%u t_ms=%u", (unsigned)ticket, (unsigned)s_qwen_audio.arm_ms);
        return;
    }
#endif
    if (cmd > 0x0fU && (cmd & 0x0fU) == QWEN_AUDIO_CMD_START_RECORDER) {
        uint32_t ticket = cmd >> 4U;
        d_err_t result = qwen_audio_start_recorder_inner(ticket);
        if (s_capture_complete && !s_capture_complete(ticket, result) && result == D_OK) {
            /* 打开完成与撤销并发时，在本轮泵送之前停止已失去归属的采集。 */
            qwen_audio_stop_recorder_inner();
        }
        return;
    }
    switch (cmd) {
    case QWEN_AUDIO_CMD_PREPARE_RECORDER:
        (void)qwen_audio_prepare_recorder_inner();
        break;
    case QWEN_AUDIO_CMD_STOP_RECORDER:
        qwen_audio_stop_recorder_inner();
        break;
    case QWEN_AUDIO_CMD_STOP_RECORDER_ACK:
    case QWEN_AUDIO_CMD_RECORDER_RELEASE:
        qwen_audio_recorder_barrier(cmd);
        break;
    case QWEN_AUDIO_CMD_EXIT:
        s_qwen_audio.exit_req = 1U;
        break;
    default:
        break;
    }
}

/**
 * @brief 在播放任务内顺序执行普通或固定提示音启动、结束与停止确认。
 * @param[in] cmd QWEN_AUDIO_CMD_* 命令。
 */
static void qwen_audio_handle_player_cmd(uint32_t cmd)
{
    switch (cmd) {
    case QWEN_AUDIO_CMD_START_CUE_PLAYER:
        /* 仅两个固定服务提示音使用此命令；同一流之后到达的普通 START
         * 不能撤销已经选择的缓冲策略。 */
        if (qwen_audio_start_player_inner() != D_OK) break;
#if (D_QWEN_DS_AUDIO_FORMAT == D_QWEN_AUDIO_FORMAT_RAW_OPUS)
        if (!s_qwen_audio.player_decoder_started && !s_qwen_audio.player_bytes) {
            s_qwen_audio.player_cue_profile = 1U;
        }
#endif
        break;
    case QWEN_AUDIO_CMD_START_PLAYER:
        (void)qwen_audio_start_player_inner();
        break;
    case QWEN_AUDIO_CMD_STOP_PLAYER:
        qwen_audio_stop_player_inner();
        break;
    case QWEN_AUDIO_CMD_STOP_PLAYER_ACK:
        qwen_audio_stop_player_inner();
        d_audio_stop_ticket_complete(&s_player_stop, s_player_stop.requested);
        break;
    case QWEN_AUDIO_CMD_FINISH_PLAYER:
        qwen_audio_finish_player_inner();
        break;
    case QWEN_AUDIO_CMD_EXIT:
        s_qwen_audio.exit_req = 1U;
        break;
    default:
        break;
    }
}

#if D_QWEN_US_AUDIO_FORMAT == D_QWEN_AUDIO_FORMAT_RAW_OPUS
/**
 * @brief 校验本周期采集与 SDK 写入的所有权。
 * @return 正在停止、票据失效、同行占用或硬件丢失时返回对应错误。
 * @note 无票据仅用于原有 PTT 按键准备，进入正式上行后必须具备采集票据。
 */
static d_err_t qwen_audio_check_capture(void)
{
    uint32_t ticket = s_qwen_audio.feeding_ticket;
    if (s_qwen_audio.recorder_stop_requested || s_qwen_audio.exit_req) return D_ERR_BUSY;
    if (ticket && s_capture_current && !s_capture_current(ticket)) return D_ERR_BUSY;
    if (s_audio_admitted && !s_audio_admitted()) return D_ERR_BUSY;
    if (!is_audio_record_open()) return D_ERR_IO;
    return D_OK;
}

/**
 * @brief 按记录的偏移续写当前帧，完整接收后才从队首取下一帧。
 * @return 无数据、等待重试或已完成本轮预算时返回 D_OK；过载和撤销返回实际错误。
 * @note 每次最多提交三帧。短写立即让出本轮，保留原帧且下一轮仍先采集实时数据。
 */
static d_err_t qwen_audio_drain_opus(void)
{
    for (unsigned i = 0U; i < QWEN_AUDIO_SEND_BUDGET; ++i) {
        d_err_t result;
        uint32_t accepted, remaining;
        if (!s_qwen_audio.opus_remaining) {
            if (cbuf_get_data_size(&s_qwen_audio.recorder_pre_cbuf) < QWEN_AUDIO_OPUS_FRAME) break;
            if (cbuf_read(&s_qwen_audio.recorder_pre_cbuf, s_qwen_audio.recorder_buf,
                          QWEN_AUDIO_OPUS_FRAME) != QWEN_AUDIO_OPUS_FRAME) return D_ERR_IO;
            s_qwen_audio.opus_remaining = QWEN_AUDIO_OPUS_FRAME;
        }
        result = qwen_audio_check_capture();
        if (result != D_OK) return result;
        remaining = s_qwen_audio.opus_remaining;
        if (s_qwen_audio.short_count) {
            if ((uint32_t)(timer_get_ms() - s_qwen_audio.short_since_ms) >= QWEN_AUDIO_WRITE_TIMEOUT_MS)
                return D_ERR_TIMEOUT;
            s_qwen_audio.retry_writes++;
        }
        accepted = c_mmi_put_recorder_data(s_qwen_audio.recorder_buf + (QWEN_AUDIO_OPUS_FRAME - remaining),
                                           remaining);
        if (accepted > remaining) return D_ERR_IO;
        s_qwen_audio.recorder_bytes += accepted;
        s_qwen_audio.opus_remaining = (uint16_t)(remaining - accepted);
        if (s_qwen_audio.opus_remaining) {
            if (!s_qwen_audio.short_count) s_qwen_audio.short_since_ms = timer_get_ms();
            s_qwen_audio.short_writes++;
            if (++s_qwen_audio.short_count >= QWEN_AUDIO_WRITE_RETRY_LIMIT) return D_ERR_TIMEOUT;
            break;
        }
        s_qwen_audio.short_count = 0U;
        if (!s_qwen_audio.recorder_first_packet_logged) {
            s_qwen_audio.recorder_first_packet_logged = 1U;
            LOGI(TAG, "recorder first packet=%u T13 rec_gen=%u t_ms=%u", QWEN_AUDIO_OPUS_FRAME,
                 (unsigned)s_qwen_audio.recorder_cycle, (unsigned)timer_get_ms());
        }
        if (s_qwen_audio.history_pending && s_qwen_audio.recorder_bytes >= s_qwen_audio.recorder_pre_bytes) {
            s_qwen_audio.history_pending = 0U;
            LOGI(TAG, "preroll drained ticket=%u frames=%u bytes=%u short=%u retries=%u drop=%u",
                 (unsigned)s_qwen_audio.feeding_ticket,
                 (unsigned)(s_qwen_audio.recorder_pre_bytes / QWEN_AUDIO_OPUS_FRAME),
                 (unsigned)s_qwen_audio.recorder_pre_bytes, (unsigned)s_qwen_audio.short_writes,
                 (unsigned)s_qwen_audio.retry_writes, (unsigned)s_qwen_audio.recorder_drop_bytes);
        }
    }
    return D_OK;
}

#if D_QWEN_WAKEUP_PREROLL_ENABLE
/**
 * @brief 在录音任务内推进一次非阻塞交接，取得停麦和 T7 确认后准备硬件。
 * @return D_OK 表示本轮推进正常，仍为 ARMED 时继续等待交接；其余结果保留实际失败原因。
 */
static d_err_t qwen_audio_open_armed(void)
{
    uint32_t ticket = s_qwen_audio.feeding_ticket;
    uint32_t released_ms;
    d_err_t result;
    if (s_qwen_audio.recorder_stop_requested || !s_capture_current(ticket)) return D_ERR_NOT_READY;
    if ((uint32_t)(timer_get_ms() - s_qwen_audio.arm_ms) >= QWEN_AUDIO_ARM_WAIT_MS) return D_ERR_TIMEOUT;
    result = s_handoff_step(ticket, &released_ms);
    if (result == D_ERR_BUSY) return D_OK;
    if (result != D_OK) return result;
    if (!s_audio_admitted() || !s_capture_current(ticket)) return D_ERR_NOT_READY;
    result = qwen_audio_prepare_recorder_inner();
    if (result != D_OK) return result;
    result = qwen_audio_check_capture();
    if (result != D_OK) return D_ERR_NOT_READY;
    LOGI(TAG, "T12_pre ticket=%u t_ms=%u t7_to_pre_ms=%u prepare_ms=%u", (unsigned)ticket,
         (unsigned)s_qwen_audio.prebuffer_ms, (unsigned)(s_qwen_audio.prebuffer_ms - released_ms),
         (unsigned)(s_qwen_audio.prebuffer_ms - s_qwen_audio.recorder_prepare_ms));
    return D_OK;
}

/**
 * @brief 用同一票据结算预录窗口、硬件就绪与正式上行意图。
 * @param[in] queued 包含本轮读取在内的本地语音字节数。
 * @return 继续收录或已转正式上行返回 D_OK；超时或票据已撤销时要求停止。
 */
static d_err_t qwen_audio_advance_preroll(uint32_t queued)
{
    uint32_t ticket = s_qwen_audio.feeding_ticket;
    uint8_t expired = queued >= QWEN_AUDIO_PREROLL_LIMIT ||
        (uint32_t)(timer_get_ms() - s_qwen_audio.prebuffer_ms) >= QWEN_AUDIO_PREROLL_MS;
    qwen_preroll_action_e action = s_preroll_advance(ticket, expired, s_qwen_audio.prebuffer_ms);
    if (action == QWEN_PREROLL_ABORT) {
        if (expired) LOGW(TAG, "preroll timeout ticket=%u bytes=%u repeat=1", (unsigned)ticket, (unsigned)queued);
        return expired ? D_ERR_TIMEOUT : D_ERR_BUSY;
    }
    if (action == QWEN_PREROLL_FEED) {
        s_qwen_audio.history_pending = 1U;
        qwen_audio_set_recorder_state(QWEN_AUDIO_RECORDER_FEEDING, "speech_start");
        if (!s_capture_complete(ticket, D_OK)) return D_ERR_BUSY;
    }
    return D_OK;
}
#endif

/**
 * @brief 分片采集到同一个 FIFO，队首暂存区和实时读取区复用原有录音缓冲。
 * @return D_OK 表示本轮正常，缓冲不足、硬件失效、超时及取消均返回错误并由录音任务清理。
 * @note 只在完整的 240 字节帧上开始 SDK 写入。发生拥塞时不覆盖历史数据。
 */
static d_err_t qwen_audio_pump_opus(void)
{
    uint8_t *input = s_qwen_audio.recorder_buf + QWEN_AUDIO_OPUS_FRAME;
    uint32_t queued = cbuf_get_data_size(&s_qwen_audio.recorder_pre_cbuf);
    d_err_t result = qwen_audio_check_capture();
    if (result != D_OK) return result;
#if D_QWEN_WAKEUP_PREROLL_ENABLE
    if (s_qwen_audio.preroll && !qwen_audio_recorder_can_feed_sdk()) {
        result = qwen_audio_advance_preroll(queued);
        if (result != D_OK) return result;
    }
#endif
    int length = _device_get_voice_data(input, QWEN_AUDIO_OPUS_FRAME);
    if (length < 0 || (uint32_t)length > QWEN_AUDIO_OPUS_FRAME) return D_ERR_IO;
    uint32_t count = (uint32_t)length;
    result = qwen_audio_check_capture();
    if (result != D_OK) {
        s_qwen_audio.recorder_drop_bytes += count;
        return result;
    }
#if D_QWEN_WAKEUP_PREROLL_ENABLE
    if (s_qwen_audio.preroll && !qwen_audio_recorder_can_feed_sdk()) {
        result = qwen_audio_advance_preroll(queued + count);
        if (result != D_OK) {
            s_qwen_audio.recorder_drop_bytes += count;
            return result;
        }
    }
#endif
    if (!count) {
        s_qwen_audio.recorder_empty_reads++;
    } else {
        if (count > QWEN_AUDIO_REC_PREBUF_SIZE - queued ||
            cbuf_write(&s_qwen_audio.recorder_pre_cbuf, input, count) != count) {
            s_qwen_audio.recorder_drop_bytes += count;
            return D_ERR_FULL;
        }
        if (!qwen_audio_recorder_can_feed_sdk()) s_qwen_audio.recorder_pre_bytes += count;
        if (!s_qwen_audio.recorder_capture_first_packet_logged && queued + count >= QWEN_AUDIO_OPUS_FRAME) {
            s_qwen_audio.recorder_capture_first_packet_logged = 1U;
            LOGI(TAG, "recorder first frame ticket=%u t_ms=%u pre=%u", (unsigned)s_qwen_audio.feeding_ticket,
                 (unsigned)timer_get_ms(), (unsigned)s_qwen_audio.recorder_pre_bytes);
        }
    }
    if (!qwen_audio_recorder_can_feed_sdk()) return D_OK;
    return qwen_audio_drain_opus();
}

#endif

/**
 * @brief 在唯一录音任务中推进采集，RAW_OPUS 保持先入先出，PCM 沿用原链路。
 */
static void qwen_audio_pump_recorder(void)
{
    if (s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_STOPPING) {
        qwen_audio_retry_recorder_stop();
        return;
    }
    if (qwen_audio_recorder_is_active() == 0U) return;
#if D_QWEN_US_AUDIO_FORMAT == D_QWEN_AUDIO_FORMAT_RAW_OPUS
    uint32_t ticket = s_qwen_audio.feeding_ticket;
    d_err_t result = D_OK;
#if D_QWEN_WAKEUP_PREROLL_ENABLE
    if (s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_ARMED) {
        result = qwen_audio_open_armed();
        if (result == D_OK && s_qwen_audio.recorder_state == QWEN_AUDIO_RECORDER_ARMED) return;
    }
#endif
    if (result == D_OK) result = qwen_audio_pump_opus();
    if (result != D_OK) {
        qwen_audio_stop_recorder_inner();
        if (ticket && s_capture_complete) s_capture_complete(ticket, result);
    }
#else
    uint32_t read_len;
    if (qwen_audio_recorder_can_feed_sdk() != 0U) {
        if (s_qwen_audio.feeding_ticket && !is_audio_record_open()) {
            uint32_t ticket = s_qwen_audio.feeding_ticket;
            qwen_audio_stop_recorder_inner();
            if (s_capture_complete) s_capture_complete(ticket, D_ERR_IO);
            return;
        }
        qwen_audio_flush_recorder_prebuffer();
    }

    read_len = (uint32_t)_device_get_voice_data(s_qwen_audio.recorder_buf, sizeof(s_qwen_audio.recorder_buf));
    if (read_len == 0U) {
        s_qwen_audio.recorder_empty_reads++;
        return;
    }

    if (s_qwen_audio.recorder_capture_first_packet_logged == 0U) {
        s_qwen_audio.recorder_capture_first_packet_logged = 1U;
        LOGI(TAG, "recorder first capture=%u state=%s",
             (unsigned)read_len,
             qwen_audio_recorder_state_name(s_qwen_audio.recorder_state));
    }

    if (qwen_audio_recorder_can_feed_sdk() == 0U) {
        qwen_audio_write_recorder_prebuffer(s_qwen_audio.recorder_buf, read_len);
        return;
    }

    qwen_audio_write_recorder_sdk(s_qwen_audio.recorder_buf, read_len);
#endif
}

/**
 * @brief 仅播放器任务调用；队满时保留本次排空通知，启停换代时取消旧通知。
 */
static void qwen_audio_notify_local_end(void)
{
    uint32_t generation = s_player_generation;
    d_err_t result = d_event_try_post(EVT_QWEN_TTS_LOCAL_END, &generation, sizeof(generation));
    s_qwen_audio.player_end_notice_pending = result == D_ERR_FULL;
    if (result != D_OK && result != D_ERR_FULL) {
        LOGW(TAG, "local drain notification rejected: gen=%u result=%d", (unsigned)generation, result);
    }
}

/**
 * @brief 从 SDK 拉取有界下行缓存，按启动门槛、预热和帧节拍喂解码。
 * @note 流结束后等待缓存排空及尾部期限，再发带播放代次的本地结束事件；不把 TTS_END 直接视为本地已静音。
 */
static void qwen_audio_pump_player(void)
{
    uint32_t now_ms;
    uint32_t cache_len;
    uint32_t space_len;
    uint32_t read_len;
    uint32_t feed_len;
    int write_len;
#if D_QWEN_WSS_DIAG_ENABLE
    uint32_t sdk_read_started_ms;
    uint32_t sdk_read_finished_ms;
#endif

    if (s_qwen_audio.player_end_notice_pending) {
        qwen_audio_notify_local_end();
        return;
    }
    if ((s_qwen_audio.player_running == 0U) || (s_qwen_audio.player_feed_enabled == 0U)) {
        return;
    }

    while (1) {
        cache_len = cbuf_get_data_size(&s_qwen_audio.player_cbuf);
        if (cache_len >= QWEN_AUDIO_PLAYER_CBUF_SIZE) {
            s_qwen_audio.player_full_writes++;
            break;
        }

        space_len = QWEN_AUDIO_PLAYER_CBUF_SIZE - cache_len;
        if (space_len > sizeof(s_qwen_audio.player_buf)) {
            space_len = sizeof(s_qwen_audio.player_buf);
        }

#if D_QWEN_WSS_DIAG_ENABLE
        sdk_read_started_ms = (uint32_t)timer_get_ms();
#endif
        read_len = c_mmi_get_player_data(s_qwen_audio.player_buf, space_len);
#if D_QWEN_WSS_DIAG_ENABLE
        sdk_read_finished_ms = (uint32_t)timer_get_ms();
        if (sdk_read_finished_ms - sdk_read_started_ms >= 100U) {
            LOGW(TAG, "player SDK read slow: gen=%u at=%u elapsed=%u bytes=%u",
                 (unsigned)qwen_audio_player_generation(), (unsigned)sdk_read_started_ms,
                 (unsigned)(sdk_read_finished_ms - sdk_read_started_ms), (unsigned)read_len);
        }
#endif
        if (read_len == 0U) {
            break;
        }
        if (!s_qwen_audio.player_has_data) {
            s_qwen_audio.player_has_data = 1U;
            s_qwen_audio.player_first_data_ms = (uint32_t)timer_get_ms();
        }
#if D_QWEN_WSS_DIAG_ENABLE
        if (!s_qwen_audio.player_sdk_first_logged) {
            s_qwen_audio.player_sdk_first_logged = 1U;
            LOGI(TAG, "player SDK first: gen=%u at=%u bytes=%u",
                 (unsigned)qwen_audio_player_generation(), (unsigned)sdk_read_finished_ms,
                 (unsigned)read_len);
        } else if (sdk_read_finished_ms - s_qwen_audio.player_last_sdk_data_ms >= 180U) {
            s_qwen_audio.player_sdk_gaps++;
            if (s_qwen_audio.player_sdk_gaps <= 4U || !(s_qwen_audio.player_sdk_gaps % 32U)) {
                LOGI(TAG, "player SDK resumed: gen=%u at=%u gap=%u bytes=%u count=%u",
                     (unsigned)qwen_audio_player_generation(), (unsigned)sdk_read_finished_ms,
                     (unsigned)(sdk_read_finished_ms - s_qwen_audio.player_last_sdk_data_ms),
                     (unsigned)read_len, (unsigned)s_qwen_audio.player_sdk_gaps);
            }
        }
        s_qwen_audio.player_last_sdk_data_ms = sdk_read_finished_ms;
#endif

        if (cbuf_write(&s_qwen_audio.player_cbuf, s_qwen_audio.player_buf, read_len) != read_len) {
            s_qwen_audio.player_full_writes++;
            break;
        }
        qwen_audio_mark_player_progress();
    }

    cache_len = cbuf_get_data_size(&s_qwen_audio.player_cbuf);

    if (s_qwen_audio.player_decoder_started == 0U) {
        uint32_t start_target = s_qwen_audio.player_cue_profile ?
            QWEN_AUDIO_PLAYER_CUE_START_THRESHOLD : QWEN_AUDIO_PLAYER_START_THRESHOLD;
        uint32_t buffered_ms = s_qwen_audio.player_has_data ?
            (uint32_t)((uint32_t)timer_get_ms() - s_qwen_audio.player_first_data_ms) : 0U;
        /* 固定提示音以有界起播延迟换取突发容忍；
         * 空输入不启动，END 与取消仍遵守原有语义。 */
        uint8_t cue_budget_elapsed = s_qwen_audio.player_cue_profile &&
            s_qwen_audio.player_has_data && buffered_ms >= QWEN_AUDIO_PLAYER_CUE_MAX_WAIT_MS;
        if ((cache_len >= start_target) ||
            ((s_qwen_audio.player_stream_ended != 0U || cue_budget_elapsed) && cache_len > 0U)) {
            s_qwen_audio.player_decoder_started = 1U;
            LOGI(TAG, "player open cache=%u end=%u cue=%u waited=%u",
                 (unsigned)cache_len,
                 (unsigned)s_qwen_audio.player_stream_ended,
                 (unsigned)s_qwen_audio.player_cue_profile, (unsigned)buffered_ms);
        } else {
            return;
        }
    }

    if (qwen_audio_player_hw_open() == 0U) {
        return;
    }

    now_ms = timer_get_ms();
    if (s_qwen_audio.player_warmup_deadline_ms != 0U) {
        if ((int32_t)(now_ms - s_qwen_audio.player_warmup_deadline_ms) < 0) {
            return;
        }
        s_qwen_audio.player_warmup_deadline_ms = 0U;
        s_qwen_audio.player_cold_warmup_done = 1U;
        LOGI(TAG, "player cold warmup done cache=%u", (unsigned)cbuf_get_data_size(&s_qwen_audio.player_cbuf));
    }

    if ((s_qwen_audio.player_last_pump_ms != 0U) &&
        ((uint32_t)(now_ms - s_qwen_audio.player_last_pump_ms) < QWEN_AUDIO_PLAYER_FEED_INTERVAL_MS)) {
        return;
    }

    s_qwen_audio.player_last_pump_ms = now_ms;
    cache_len = cbuf_get_data_size(&s_qwen_audio.player_cbuf);
    if (cache_len == 0U) {
        if (s_qwen_audio.player_stream_ended != 0U) {
            if (s_qwen_audio.player_tail_deadline_ms == 0U) {
                s_qwen_audio.player_tail_deadline_ms = now_ms + QWEN_AUDIO_PLAYER_TAIL_DRAIN_MS;
            } else if ((int32_t)(now_ms - s_qwen_audio.player_tail_deadline_ms) >= 0) {
                s_qwen_audio.player_running = 0U;
                s_qwen_audio.player_feed_enabled = 0U;
                s_qwen_audio.player_decoder_started = 0U;
                s_qwen_audio.player_stream_ended = 0U;
                s_qwen_audio.player_last_pump_ms = 0U;
                s_qwen_audio.player_last_progress_ms = 0U;
                s_qwen_audio.player_tail_deadline_ms = 0U;
                s_qwen_audio.player_warmup_deadline_ms = 0U;
                cbuf_clear(&s_qwen_audio.player_cbuf);
                _device_rbuf_clear();
                _device_net_audio_play(false);
                LOGI(TAG, "player drained fmt=%s bytes=%u play_ms=%u empty=%u full=%u",
                     QWEN_AUDIO_PLAYER_FORMAT_NAME,
                     (unsigned)s_qwen_audio.player_bytes,
                     (unsigned)qwen_audio_calc_player_ms(s_qwen_audio.player_bytes),
                     (unsigned)s_qwen_audio.player_empty_reads,
                     (unsigned)s_qwen_audio.player_full_writes);
                qwen_audio_notify_local_end();
            }
        } else {
            s_qwen_audio.player_empty_reads++;
#if D_QWEN_WSS_DIAG_ENABLE
            if (s_qwen_audio.player_empty_reads <= 4U ||
                (s_qwen_audio.player_empty_reads % 32U) == 0U) {
                LOGW(TAG, "player feed empty: gen=%u at=%u count=%u fed=%u since_progress=%u",
                     (unsigned)qwen_audio_player_generation(), (unsigned)now_ms,
                     (unsigned)s_qwen_audio.player_empty_reads, (unsigned)s_qwen_audio.player_bytes,
                     (unsigned)(now_ms - s_qwen_audio.player_last_progress_ms));
            }
#endif
        }
        return;
    }

    s_qwen_audio.player_tail_deadline_ms = 0U;
    feed_len = cache_len;
    if (feed_len > QWEN_AUDIO_PLAYER_FEED_CHUNK) {
        feed_len = QWEN_AUDIO_PLAYER_FEED_CHUNK;
    }

    read_len = cbuf_read(&s_qwen_audio.player_cbuf, s_qwen_audio.player_buf, feed_len);
    if (read_len == 0U) {
        s_qwen_audio.player_empty_reads++;
        return;
    }

    write_len = _device_write_voice_data(s_qwen_audio.player_buf, read_len);
    if ((write_len <= 0) || ((uint32_t)write_len != read_len)) {
        s_qwen_audio.player_full_writes++;
        LOGW(TAG, "player device write short: req=%u write=%d",
             (unsigned)read_len,
             write_len);
    }
    if (write_len > 0) {
        s_qwen_audio.player_bytes += (uint32_t)write_len;
        qwen_audio_mark_player_progress();
    }
    if ((s_qwen_audio.player_first_packet_logged == 0U) &&
        (write_len > 0) && ((uint32_t)write_len == read_len)) {
        s_qwen_audio.player_first_packet_logged = 1U;
        LOGI(TAG, "player first packet=%d gen=%u t_ms=%u profile=%s", write_len,
             (unsigned)qwen_audio_player_generation(), (unsigned)timer_get_ms(),
             s_qwen_audio.player_cue_profile ? "cue" : "normal");
    }
}

/**
 * @brief 消费播放队列并持续泵送下行数据，退出前请求停止。
 * @param[in] priv 任务兼容参数，本实现不使用。
 */
static void qwen_audio_player_task(void *priv)
{
    void *msg;
    int ret;
    uint32_t cmd;
    int timeout;

    (void)priv;
    LOGI(TAG, "player task start");
    while (s_qwen_audio.exit_req == 0U) {
        timeout = (s_qwen_audio.player_running != 0U) ? 1 : 0;
        if (s_qwen_audio.player_end_notice_pending) timeout = 5; /* 队满时等五个 tick，命令仍可立即唤醒。 */
        msg = NULL;
        ret = os_q_pend(&s_qwen_audio.player_msg_q, timeout, &msg);
        if (ret == 0) {
            cmd = (uint32_t)(uintptr_t)msg;
            QWEN_TRACE("player cmd=%u", (unsigned)cmd);
            qwen_audio_handle_player_cmd(cmd);
        }
        qwen_audio_pump_player();
    }

    qwen_audio_stop_player_inner();
    LOGI(TAG, "player task exit");
    s_qwen_audio.player_task_pid = 0;
}

/**
 * @brief 消费录音队列，泵送采集并输出有界统计。
 * @param[in] priv 任务兼容参数，本实现不使用。
 */
static void qwen_audio_task(void *priv)
{
    void *msg;
    int ret;
    uint32_t cmd;
    int timeout;

    (void)priv;
    LOGI(TAG, "audio task start");
    while (s_qwen_audio.exit_req == 0U) {
        /* 封闭重投后只等队列消息，播放器有独立的工作任务。 */
        timeout = qwen_audio_recorder_is_active() || s_qwen_audio.stop_retry_pending ? 1 : 0;
        msg = NULL;
        ret = os_q_pend(&s_qwen_audio.msg_q, timeout, &msg);
        if (ret == 0) {
            cmd = (uint32_t)(uintptr_t)msg;
            QWEN_TRACE("cmd=%u", (unsigned)cmd);
            qwen_audio_handle_recorder_cmd(cmd);
        }
        qwen_audio_pump_recorder();
        qwen_audio_log_stats_if_needed();
    }

    qwen_audio_stop_recorder_inner();
    LOGI(TAG, "audio task exit");
    s_qwen_audio.task_pid = 0;
}

/**
 * @brief 尝试向录音任务投递一个命令字。
 * @param[in] cmd 录音命令与可选启动票据。
 * @return 入队成功返回 D_OK，否则返回未初始化或队列满。
 */
static d_err_t qwen_audio_post_recorder_cmd(uint32_t cmd)
{
    if (!s_qwen_audio.is_initialized) return D_ERR_NOT_READY;
    if (os_q_post(&s_qwen_audio.msg_q, (void *)(uintptr_t)cmd) != 0) {
        LOGW(TAG, "post cmd failed: %u", (unsigned)cmd);
        return D_ERR_FULL;
    }
    return D_OK;
}

/**
 * @brief 已初始化时尝试投递播放命令，失败仅记录日志。
 * @param[in] cmd 播放命令编号。
 */
static void qwen_audio_post_player_cmd(uint32_t cmd)
{
    if (s_qwen_audio.is_initialized == 0U) {
        return;
    }

    if (os_q_post(&s_qwen_audio.player_msg_q, (void *)(uintptr_t)cmd) != 0) {
        LOGW(TAG, "post player cmd failed: %u", (unsigned)cmd);
    }
}

/**
 * @brief 初始化共享音频、静态缓冲及录音和播放工作任务；完整合同见 qwen_audio.h。
 */
d_err_t qwen_audio_init(void)
{
    if (s_qwen_audio.is_initialized != 0U) {
        return D_OK;
    }

    memset(&s_qwen_audio, 0, sizeof(s_qwen_audio));
    s_qwen_audio.player_volume_percent = QWEN_AUDIO_PLAY_VOLUME;
    s_qwen_audio.player_restore_volume_percent = QWEN_AUDIO_PLAY_VOLUME;
    if (audio_stream_volume_init() != 0) {
        return D_ERR_IO;
    }
    audio_stream_init(D_QWEN_DS_SAMPLE_RATE, 16, 1);
    if (audio_stream_set_play_volume(QWEN_AUDIO_PLAY_VOLUME) != 0) {
        return D_ERR_NOT_READY;
    }
    cbuf_init(&s_qwen_audio.recorder_pre_cbuf, s_qwen_audio.recorder_pre_cbuf_mem, sizeof(s_qwen_audio.recorder_pre_cbuf_mem));
    cbuf_init(&s_qwen_audio.player_cbuf, s_qwen_audio.player_cbuf_mem, sizeof(s_qwen_audio.player_cbuf_mem));
    if (os_q_create(&s_qwen_audio.msg_q, 8) != OS_NO_ERR) {
        return D_ERR_IO;
    }
    if (os_q_create(&s_qwen_audio.player_msg_q, 8) != OS_NO_ERR) {
        os_q_del(&s_qwen_audio.msg_q, OS_DEL_ALWAYS);
        return D_ERR_IO;
    }
    if (thread_fork("qwen_audio", QWEN_AUDIO_TASK_PRIO, QWEN_AUDIO_TASK_STACK, 0,
                    &s_qwen_audio.task_pid, qwen_audio_task, NULL) != OS_NO_ERR) {
        os_q_del(&s_qwen_audio.player_msg_q, OS_DEL_ALWAYS);
        os_q_del(&s_qwen_audio.msg_q, OS_DEL_ALWAYS);
        memset(&s_qwen_audio, 0, sizeof(s_qwen_audio));
        return D_ERR_IO;
    }
    if (thread_fork("qwen_play", QWEN_AUDIO_PLAYER_TASK_PRIO, QWEN_AUDIO_PLAYER_TASK_STACK, 0,
                    &s_qwen_audio.player_task_pid, qwen_audio_player_task, NULL) != OS_NO_ERR) {
        thread_kill(&s_qwen_audio.task_pid, KILL_WAIT);
        s_qwen_audio.task_pid = 0;
        os_q_del(&s_qwen_audio.player_msg_q, OS_DEL_ALWAYS);
        os_q_del(&s_qwen_audio.msg_q, OS_DEL_ALWAYS);
        memset(&s_qwen_audio, 0, sizeof(s_qwen_audio));
        return D_ERR_IO;
    }
    s_qwen_audio.is_initialized = 1U;
    LOGI(TAG, "audio init done");
    return D_OK;
}

/**
 * @brief 读取本模块已完成初始化的标记；完整合同见 qwen_audio.h。
 */
uint8_t qwen_audio_is_initialized(void)
{
    return s_qwen_audio.is_initialized;
}

/**
 * @brief 检查播放意图、尾部、硬件视图或本地缓冲是否仍活动；完整合同见 qwen_audio.h。
 */
uint8_t qwen_audio_is_player_active(void)
{
    if (s_qwen_audio.is_initialized == 0U) {
        return 0U;
    }

    if ((s_qwen_audio.player_running != 0U) ||
        (s_qwen_audio.player_stream_ended != 0U) ||
        ((s_qwen_audio.player_last_progress_ms != 0U) &&
         (qwen_audio_player_hw_open() != 0U)) ||
        (cbuf_get_data_size(&s_qwen_audio.player_cbuf) != 0U)) {
        return 1U;
    }

    return 0U;
}

/**
 * @brief 检查运行播放器距上次进展是否达到给定期限；完整合同见 qwen_audio.h。
 */
uint8_t qwen_audio_is_player_stalled(uint32_t timeout_ms)
{
    uint32_t idle_ms;

    if ((s_qwen_audio.is_initialized == 0U) ||
        (s_qwen_audio.player_running == 0U) ||
        (timeout_ms == 0U) ||
        (s_qwen_audio.player_last_progress_ms == 0U)) {
        return 0U;
    }

    idle_ms = (uint32_t)((uint32_t)timer_get_ms() -
                         s_qwen_audio.player_last_progress_ms);
    return (idle_ms >= timeout_ms) ? 1U : 0U;
}

/**
 * @brief 投递退出并等待两个生产任务，再删除队列和清空本模块状态；完整合同见 qwen_audio.h。
 */
void qwen_audio_deinit(void)
{
    if (s_qwen_audio.is_initialized == 0U) {
        return;
    }

    if (s_capture_complete) s_capture_complete(0U, D_OK);
    qwen_audio_post_recorder_cmd(QWEN_AUDIO_CMD_EXIT);
    qwen_audio_post_player_cmd(QWEN_AUDIO_CMD_EXIT);
    if (s_qwen_audio.player_task_pid != 0) {
        thread_kill(&s_qwen_audio.player_task_pid, KILL_WAIT);
        s_qwen_audio.player_task_pid = 0;
    }
    if (s_qwen_audio.task_pid != 0) {
        thread_kill(&s_qwen_audio.task_pid, KILL_WAIT);
        s_qwen_audio.task_pid = 0;
    }
    if (qwen_audio_player_hw_open() != 0U) {
        _device_rbuf_clear();
        _device_net_audio_play(false);
    }
    os_q_del(&s_qwen_audio.player_msg_q, OS_DEL_ALWAYS);
    os_q_del(&s_qwen_audio.msg_q, OS_DEL_ALWAYS);
    memset(&s_recorder_stop, 0, sizeof(s_recorder_stop));
    memset(&s_player_stop, 0, sizeof(s_player_stop));
    memset(&s_qwen_audio, 0, sizeof(s_qwen_audio));
}

/**
 * @brief 提交固定服务提示音播放器准备，并有限等待硬件及预热；完整合同见 qwen_audio.h。
 */
void qwen_audio_prepare_player(void)
{
    qwen_audio_post_player_cmd(QWEN_AUDIO_CMD_START_CUE_PLAYER);
    qwen_audio_wait_player_ready(QWEN_AUDIO_SWITCH_WAIT_TICKS);
    if (s_qwen_audio.player_running != 0U) {
        os_time_dly(QWEN_AUDIO_READY_CUE_WARMUP_TICKS);
    }
}

/**
 * @brief 提交预采集准备并有限等待 PREBUFFERING 或 FEEDING；完整合同见 qwen_audio.h。
 */
d_err_t qwen_audio_prepare_recorder(void)
{
    qwen_audio_post_recorder_cmd(QWEN_AUDIO_CMD_PREPARE_RECORDER);
    return qwen_audio_wait_recorder_ready(QWEN_AUDIO_RECORDER_READY_WAIT_TICKS);
}

#if D_QWEN_WAKEUP_PREROLL_ENABLE
/** @brief 只投递预录票据，采集任务异步等待交接，完整合同见 qwen_audio.h。 */
d_err_t qwen_audio_arm_recorder(uint32_t ticket)
{
    if (!ticket || ticket > QWEN_AUDIO_CAPTURE_TICKET_MAX) return D_ERR_INVALID_ARG;
    if (!s_capture_current || !s_capture_complete || !s_audio_admitted ||
        !s_handoff_step || !s_preroll_advance) return D_ERR_NOT_READY;
    return qwen_audio_post_recorder_cmd((ticket << 4U) | QWEN_AUDIO_CMD_ARM_RECORDER);
}
#endif

/**
 * @brief 非阻塞投递开始向 SDK 送录音数据的命令；完整合同见 qwen_audio.h。
 */
d_err_t qwen_audio_start_recorder(uint32_t ticket)
{
    if (!ticket || ticket > QWEN_AUDIO_CAPTURE_TICKET_MAX) return D_ERR_INVALID_ARG;
    return qwen_audio_post_recorder_cmd((ticket << 4U) | QWEN_AUDIO_CMD_START_RECORDER);
}

/**
 * @brief 先禁止继续喂 SDK，再投递录音停止意图；完整合同见 qwen_audio.h。
 */
void qwen_audio_stop_recorder(void)
{
    s_qwen_audio.recorder_stop_requested = 1U;
    if (s_capture_complete) s_capture_complete(0U, D_OK);
    qwen_audio_post_recorder_cmd(QWEN_AUDIO_CMD_STOP_RECORDER);
}

/**
 * @brief 非阻塞投递普通下行播放启动命令；完整合同见 qwen_audio.h。
 */
void qwen_audio_start_player(void)
{
    qwen_audio_post_player_cmd(QWEN_AUDIO_CMD_START_PLAYER);
}

/**
 * @brief 投递流结束标记，让已缓存音频按尾部排空；完整合同见 qwen_audio.h。
 */
void qwen_audio_finish_player(void)
{
    qwen_audio_post_player_cmd(QWEN_AUDIO_CMD_FINISH_PLAYER);
}

/**
 * @brief 非阻塞投递播放器停止命令；完整合同见 qwen_audio.h。
 */
void qwen_audio_stop_player(void)
{
    qwen_audio_post_player_cmd(QWEN_AUDIO_CMD_STOP_PLAYER);
}

/**
 * @brief 读取播放器启停推进的当前代次；完整合同见 qwen_audio.h。
 */
uint32_t qwen_audio_player_generation(void)
{
    return s_player_generation;
}

/**
 * @brief 同时请求停止录音与播放，不等待底层收尾；完整合同见 qwen_audio.h。
 */
void qwen_audio_stop_all(void)
{
    qwen_audio_stop_recorder();
    qwen_audio_stop_player();
}

/**
 * @brief 排空两个 Qwen 生产队列，再等待共享音频 FIFO 屏障和实际 STOP；完整合同见 qwen_audio.h。
 */
d_err_t qwen_audio_stop_all_wait(uint32_t timeout_ms)
{
    uint32_t start_ms;

    if (!s_qwen_audio.is_initialized) return D_OK;
    if (!timeout_ms) return D_ERR_INVALID_ARG;
    (void)d_audio_stop_ticket_begin(&s_recorder_stop);
    (void)d_audio_stop_ticket_begin(&s_player_stop);
    s_qwen_audio.recorder_stop_requested = 1U;
    if (s_capture_complete) s_capture_complete(0U, D_OK);
    if (!s_recorder_stop.submitted) {
        if (os_q_post(&s_qwen_audio.msg_q,
                      (void *)(uintptr_t)QWEN_AUDIO_CMD_STOP_RECORDER_ACK) != 0)
            return D_ERR_FULL;
        d_audio_stop_ticket_submitted(&s_recorder_stop);
    }
    if (!s_player_stop.submitted) {
        if (os_q_post(&s_qwen_audio.player_msg_q,
                      (void *)(uintptr_t)QWEN_AUDIO_CMD_STOP_PLAYER_ACK) != 0)
            return D_ERR_FULL;
        d_audio_stop_ticket_submitted(&s_player_stop);
    }
    start_ms = timer_get_ms();
    do {
        if (d_audio_stop_ticket_ready(&s_recorder_stop) &&
            d_audio_stop_ticket_ready(&s_player_stop)) {
            uint32_t elapsed = (uint32_t)(timer_get_ms() - start_ms);
            d_err_t result;
            if (elapsed >= timeout_ms) return D_ERR_TIMEOUT;
            /* 仅生命周期任务写确认序号。回传队满时保留两张票，下次只重投释放命令。 */
            if (s_qwen_audio.recorder_confirmed != s_recorder_stop.requested) {
                result = d_audio_shared_stop_wait(timeout_ms - elapsed);
                if (result != D_OK) return result;
                s_qwen_audio.recorder_confirmed = s_recorder_stop.requested;
            }
            if (os_q_post(&s_qwen_audio.msg_q,
                          (void *)(uintptr_t)QWEN_AUDIO_CMD_RECORDER_RELEASE) != 0)
                return D_ERR_FULL;
            d_audio_stop_ticket_finish(&s_recorder_stop);
            d_audio_stop_ticket_finish(&s_player_stop);
            return D_OK;
        }
        os_time_dly(1);
    } while ((uint32_t)(timer_get_ms() - start_ms) < timeout_ms);
    return D_ERR_TIMEOUT;
}

/**
 * @brief 同步设置共享播放音量，成功后更新本地确认值；完整合同见 qwen_audio.h。
 */
d_err_t qwen_audio_set_player_volume(uint8_t volume_percent)
{
    uint8_t new_volume_percent;
    uint8_t old_volume_percent;

    new_volume_percent = qwen_audio_clamp_volume(volume_percent);
    old_volume_percent = s_qwen_audio.player_volume_percent;
    if (audio_stream_set_play_volume((int)new_volume_percent) != 0) {
        LOGW(TAG, "player hw volume set failed: %u", (unsigned)new_volume_percent);
        return D_ERR_IO;
    }
    s_qwen_audio.player_volume_percent = new_volume_percent;
    if (new_volume_percent > QWEN_AUDIO_VOLUME_MIN) {
        s_qwen_audio.player_restore_volume_percent = new_volume_percent;
        s_qwen_audio.is_player_muted = 0U;
    } else {
        s_qwen_audio.is_player_muted = 1U;
    }

    LOGI(TAG, "player volume %u -> %u",
         (unsigned)old_volume_percent,
         (unsigned)new_volume_percent);
    return D_OK;
}

/**
 * @brief 在本地确认音量基础上同步调整并截断到 0～100；完整合同见 qwen_audio.h。
 */
d_err_t qwen_audio_adjust_player_volume(int8_t step_percent)
{
    int16_t new_volume_percent;

    new_volume_percent = (int16_t)s_qwen_audio.player_volume_percent + (int16_t)step_percent;
    if (new_volume_percent < (int16_t)QWEN_AUDIO_VOLUME_MIN) {
        new_volume_percent = (int16_t)QWEN_AUDIO_VOLUME_MIN;
    } else if (new_volume_percent > (int16_t)QWEN_AUDIO_VOLUME_MAX) {
        new_volume_percent = (int16_t)QWEN_AUDIO_VOLUME_MAX;
    }

    return qwen_audio_set_player_volume((uint8_t)new_volume_percent);
}

/**
 * @brief 同步静音或恢复上次非零音量；完整合同见 qwen_audio.h。
 */
d_err_t qwen_audio_set_player_mute(uint8_t is_mute)
{
    uint8_t restore_volume_percent;

    if (is_mute != 0U) {
        if (s_qwen_audio.player_volume_percent > QWEN_AUDIO_VOLUME_MIN) {
            s_qwen_audio.player_restore_volume_percent = s_qwen_audio.player_volume_percent;
        }
        return qwen_audio_set_player_volume(QWEN_AUDIO_VOLUME_MIN);
    }

    restore_volume_percent = s_qwen_audio.player_restore_volume_percent;
    if (restore_volume_percent == QWEN_AUDIO_VOLUME_MIN) {
        restore_volume_percent = QWEN_AUDIO_PLAY_VOLUME;
    }
    return qwen_audio_set_player_volume(restore_volume_percent);
}

/**
 * @brief 读取最近一次硬件设置成功后的缓存音量；完整合同见 qwen_audio.h。
 */
uint8_t qwen_audio_get_player_volume(void)
{
    return s_qwen_audio.player_volume_percent;
}

#endif

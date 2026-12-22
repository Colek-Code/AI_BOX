/** @file xiaole_wakeup.c @brief 小乐监听、双通道采样、事件代次与库任务退出编排。 */
#include "config/app_config.h"

#if D_FEATURE_XIAOLE_WAKEUP

#include "xiaole_wakeup.h"
#include "xiaole_sdk_release.h"
#include "modules/services/audio/d_audio_stop_ticket.h"
#include "framework/d_event_bus.h"
#include "framework/d_log.h"
#include "server/audio_server.h"
#include "server/server_core.h"
#include "os/os_api.h"
#include "system/includes.h"
#include "spinlock.h"
#include "sdk/lx_aec_limit.h"
#include <stdint.h>
#include <string.h>

#define TAG "XIAOLE"

#ifndef D_XIAOLE_MIC_ADC_CHANNEL
#define D_XIAOLE_MIC_ADC_CHANNEL CONFIG_AISP_MIC0_ADC_CHANNEL
#endif

#ifndef D_XIAOLE_REF_ADC_CHANNEL
#define D_XIAOLE_REF_ADC_CHANNEL 0U
#endif

#ifndef D_XIAOLE_MIC_GAIN
#define D_XIAOLE_MIC_GAIN CONFIG_AISP_MIC_ADC_GAIN
#endif

#ifndef D_XIAOLE_SAMPLE_RATE
#define D_XIAOLE_SAMPLE_RATE 16000U
#endif

#ifndef D_XIAOLE_MPO_DP
#define D_XIAOLE_MPO_DP 6
#endif

#ifndef D_XIAOLE_ENC_BUF_SIZE
#define D_XIAOLE_ENC_BUF_SIZE (8U * 1024U)
#endif

#ifndef D_XIAOLE_TASK_PRIO
#define D_XIAOLE_TASK_PRIO 11
#endif

#ifndef D_XIAOLE_TASK_STACK
#define D_XIAOLE_TASK_STACK (4U * 1024U)
#endif

#ifndef D_XIAOLE_TASK_Q_SIZE
#define D_XIAOLE_TASK_Q_SIZE 64
#endif

#ifndef D_XIAOLE_START_DELAY_TICKS
#define D_XIAOLE_START_DELAY_TICKS 20
#endif

#define XIAOLE_CMD_START 1U
#define XIAOLE_CMD_STOP 2U
#define XIAOLE_CMD_WAKEUP 3U
#define XIAOLE_CMD_EXIT 4U
#define XIAOLE_CMD_STOP_ACK 5U
#define XIAOLE_CMD_ENC_ERR 6U
#define XIAOLE_FAULT_POLL_TICKS 50
/* SDK 每拍 10 ms。队列等待控制空闲轮询，毫秒期限限制连续命令下的补投频率。 */
#define XIAOLE_WAKEUP_RETRY_MAX 3U
#define XIAOLE_WAKEUP_RETRY_TICKS 2
#define XIAOLE_WAKEUP_RETRY_INTERVAL_MS 20U
#define XIAOLE_MAX_FRAME_SAMPLES 160U

typedef enum {
    XIAOLE_STATE_STOPPED = 0,
    XIAOLE_STATE_STARTING,
    XIAOLE_STATE_LISTENING,
    XIAOLE_STATE_STOPPING,
} xiaole_wakeup_state_e;

typedef enum {
    XIAOLE_NOTICE_CANCEL,
    XIAOLE_NOTICE_WAIT,
    XIAOLE_NOTICE_READY,
} xiaole_notice_eligibility_e;

typedef struct {
    uint8_t is_initialized;       /**< 工作任务创建成功后允许投递命令。 */
    uint8_t exit_req;             /**< 工作任务执行 EXIT 且停录成功后退出循环。 */
    uint8_t wakeup_pending;       /**< 唤醒命令已入队，尚未由工作任务接管或撤销。 */
    uint8_t wakeup_posting;       /**< 投递返回前允许工作任务消费已到队的命令。 */
    uint8_t encoder_fault;        /**< 编码器已失效，仅在真实停止成功后复位。 */
    uint32_t encoder_errors;      /**< 当前服务累计收到的有效编码器错误次数。 */
    uint32_t recovery_post_failures; /**< 错误命令未入队次数，工作任务仍会检查锁存。 */
    uint32_t wakeup_post_failures;   /**< 唤醒命令未入队次数，下一次检测可重新申请。 */
    volatile xiaole_wakeup_state_e state; /**< 采集阶段，STOPPING 时编码器或算法仍可能占用资源。 */
    volatile d_err_t stop_result;  /**< 工作任务最近一次收尾结果，不作为停止票据的完成确认。 */
    d_err_t checked_result;        /**< 停止票据独占的完成结果，普通 STOP 不能覆盖。 */
    uint8_t is_start_posting;      /**< 已取得启动资格，尚未结束队列投递。 */
    uint8_t is_detected_notice_active; /**< 停止锁保护，从工作任务接管检测到停录失败或通知结束。 */
    uint32_t stop_posts_in_flight; /**< 停止锁内计数，含尚未从队列投递返回的普通 STOP 和 STOP_ACK。 */
    uint8_t stop_admission_closed; /**< 受检关停完成后封闭新票据，EXIT 投递失败时重开。 */
    uint32_t control_epoch;        /**< 停止锁内受理控制命令、新建停止票据或关停时递增，撤销旧检测。 */
    int32_t control_balance;       /**< START 和普通 STOP 投递成功数减去消费数，先消费时可为负。 */
    uint32_t wakeup_control_epoch; /**< 回调锁存的控制代次，停录后用于判断检测是否仍有效。 */
    /* 以下通知字段由工作任务独占。 */
    uint8_t detected_notice_deferred;     /**< 停录成功后待首投，等待控制投递返回不消耗补投次数。 */
    uint8_t detected_notice_pending;      /**< 总线队满，已安排限时补投。 */
    uint8_t detected_notice_retries_left; /**< 队满后剩余补投次数，不含首投。 */
    uint32_t detected_notice_generation;  /**< 待投事件携带的监听会话代次。 */
    uint32_t detected_notice_control_epoch; /**< 待投检测沿用的回调控制代次。 */
    uint32_t detected_notice_next_ms;     /**< 仅补投挂起时有效，表示下次允许尝试的单调毫秒时刻。 */
    uint32_t detected_post_retries;       /**< 本次服务中补投成功或仍遇队满的累计次数。 */
    uint32_t detected_post_drops;         /**< 总线拒绝且无法再补投的累计次数，不含控制撤销。 */
    uint8_t algorithm_started;            /**< 算法已启动，完整释放后清零。 */
    volatile uint8_t algorithm_stop_failed; /**< 算法初始化或释放失败，保留资源并禁止重开。 */
    volatile uint8_t shutting_down;        /**< 关停开始后拒绝新启动和普通停止，保留受检停止入口。 */
    volatile uint32_t listening_generation; /**< 当前或最近一次启动采用的会话代次，停录后供通知核对。 */
    volatile uint32_t wakeup_callback_ms;  /**< 本轮首个有效回调的单调毫秒，仅供工作任务计时。 */
    int task_pid;
    struct server *enc_server;
} xiaole_wakeup_ctx_t;

static xiaole_wakeup_ctx_t s_xiaole_ctx;
static d_audio_stop_ticket_t s_xiaole_stop;
static DEFINE_SPINLOCK(s_xiaole_stop_lock);
/* 跨服务重建保留编号，同一会话的旧编码器回调也不能影响新实例。 */
static uint32_t s_encoder_instance;

static d_err_t xiaole_wakeup_post_cmd(uint32_t cmd, uint32_t generation);
static d_err_t xiaole_enc_stop_inner(void);

/**
 * @brief 算法检测有效且仍在监听时投递带代次的唤醒命令。
 * @param[in] data 算法数据，本实现不使用。
 * @param[in] len 算法数据长度，本实现不使用。
 * @param[in] type 检测类型，小于 1 时忽略。
 * @note 锁内锁存本次检测的控制代次，锁外投递。先行消费或停止会撤销预留。
 */
static void xiaole_wakeup_callback(void *data, int len, int type)
{
    (void)data;
    (void)len;
    if (type < 1) return;
    spin_lock(&s_xiaole_stop_lock);
    if (s_xiaole_ctx.state != XIAOLE_STATE_LISTENING || s_xiaole_ctx.shutting_down ||
        s_xiaole_ctx.encoder_fault || s_xiaole_stop.pending ||
        s_xiaole_ctx.wakeup_pending || s_xiaole_ctx.wakeup_posting) {
        spin_unlock(&s_xiaole_stop_lock);
        return;
    }
    const uint32_t generation = s_xiaole_ctx.listening_generation;
    const uint32_t instance = s_encoder_instance;
    s_xiaole_ctx.wakeup_posting = 1U;
    s_xiaole_ctx.wakeup_control_epoch = s_xiaole_ctx.control_epoch;
    s_xiaole_ctx.wakeup_callback_ms = (uint32_t)timer_get_ms();
    spin_unlock(&s_xiaole_stop_lock);

    const d_err_t result = xiaole_wakeup_post_cmd(XIAOLE_CMD_WAKEUP, generation);
    spin_lock(&s_xiaole_stop_lock);
    if (result != D_OK) s_xiaole_ctx.wakeup_post_failures++;
    if (s_xiaole_ctx.wakeup_posting && instance == s_encoder_instance) {
        s_xiaole_ctx.wakeup_posting = 0U;
        s_xiaole_ctx.wakeup_pending = result == D_OK && !s_xiaole_ctx.encoder_fault;
        if (!s_xiaole_ctx.wakeup_pending) s_xiaole_ctx.wakeup_callback_ms = 0U;
    }
    spin_unlock(&s_xiaole_stop_lock);
}

/**
 * @brief 拆分交错参考与麦克风 PCM，并向算法提交有界采样。
 * @param[in] file VFS 兼容参数，本实现不使用。
 * @param[in] data 交错双通道 16 位 PCM，调用期间借用。
 * @param[in] len 输入字节数；本次最多处理 XIAOLE_MAX_FRAME_SAMPLES 个双通道样本。
 * @return 空数据或零长度返回 0；其余按 VFS 合同返回原 len。
 * @note 超过本地帧上限的尾部不送算法，返回值仍是原输入长度。
 */
static int xiaole_enc_vfs_fwrite(void *file, void *data, u32 len)
{
    short *pcm_data;
    short mic_buf[XIAOLE_MAX_FRAME_SAMPLES];
    short ref_buf[XIAOLE_MAX_FRAME_SAMPLES];
    uint32_t sample_count;
    uint32_t index;

    (void)file;
    if ((data == NULL) || (len == 0U)) {
        return 0;
    }

    pcm_data = (short *)data;
    sample_count = len / (2U * sizeof(short));
    if (sample_count > XIAOLE_MAX_FRAME_SAMPLES) {
        sample_count = XIAOLE_MAX_FRAME_SAMPLES;
    }

    for (index = 0U; index < sample_count; index++) {
        ref_buf[index] = pcm_data[index * 2U];
        mic_buf[index] = pcm_data[(index * 2U) + 1U];
    }

    (void)lx_aec_mic_data((char *)mic_buf, (int)(sample_count * sizeof(short)));
    (void)lx_aec_ref_data((char *)ref_buf, (int)(sample_count * sizeof(short)));
    return (int)len;
}

/**
 * @brief 响应静态 VFS 关闭，无独立文件资源。
 * @param[in] file 兼容参数，本实现不使用。
 * @return 固定返回 0。
 */
static int xiaole_enc_vfs_fclose(void *file)
{
    (void)file;
    return 0;
}

/**
 * @brief 为实时采样 VFS 返回无固定文件长度。
 * @param[in] file 兼容参数，本实现不使用。
 * @return 固定返回 0。
 */
static int xiaole_enc_vfs_flen(void *file)
{
    (void)file;
    return 0;
}

static const struct audio_vfs_ops s_xiaole_enc_vfs_ops = {
    .fwrite = xiaole_enc_vfs_fwrite,
    .fclose = xiaole_enc_vfs_fclose,
    .flen = xiaole_enc_vfs_flen,
};

/**
 * @brief 锁存当前编码器故障并唤醒资源所有者，同一故障只投递一次。
 * @param[in] priv 注册时按值传递的编码器实例编号。
 * @param[in] argc SDK 事件参数数量。
 * @param[in] argv 回调期间借用的事件数组，首项为事件类型。
 * @note 回调不关闭编码器。投递失败时工作任务按锁存恢复。
 */
static void xiaole_enc_event_handler(void *priv, int argc, int *argv)
{
    if (!argv || argc < 1 || argv[0] != AUDIO_SERVER_EVENT_ERR) return;
    const uint32_t instance = (uint32_t)(uintptr_t)priv;
    spin_lock(&s_xiaole_stop_lock);
    if (!instance || instance != s_encoder_instance ||
        (s_xiaole_ctx.state != XIAOLE_STATE_STARTING && s_xiaole_ctx.state != XIAOLE_STATE_LISTENING)) {
        spin_unlock(&s_xiaole_stop_lock);
        return;
    }
    const uint8_t first = !s_xiaole_ctx.encoder_fault;
    s_xiaole_ctx.encoder_fault = 1U;
    s_xiaole_ctx.encoder_errors++;
    spin_unlock(&s_xiaole_stop_lock);
    if (!first) return;
    if (xiaole_wakeup_post_cmd(XIAOLE_CMD_ENC_ERR, instance) != D_OK) {
        spin_lock(&s_xiaole_stop_lock);
        s_xiaole_ctx.recovery_post_failures++;
        spin_unlock(&s_xiaole_stop_lock);
    }
    d_event_post(EVT_XIAOLE_WAKEUP_ERROR, NULL, 0);
}

/**
 * @brief 打开可复用编码服务并注册错误回调。
 * @return 已有或打开成功返回 D_OK；打开失败返回 D_ERR_IO。
 */
static d_err_t xiaole_enc_open(void)
{
    if (s_xiaole_ctx.enc_server != NULL) {
        return D_OK;
    }

    s_xiaole_ctx.enc_server = server_open("audio_server", "enc");
    if (s_xiaole_ctx.enc_server == NULL) {
        LOGE(TAG, "open enc server failed");
        return D_ERR_IO;
    }

    server_register_event_handler(s_xiaole_ctx.enc_server, (void *)(uintptr_t)s_encoder_instance,
                                  xiaole_enc_event_handler);
    return D_OK;
}

/**
 * @brief 由小乐任务初始化算法并打开双通道麦克风采样。
 * @param[in] generation 本次监听会话代次。
 * @return 监听已活动或启动成功返回 D_OK；状态冲突返回 D_ERR_BUSY；算法、编码器失败返回 D_ERR_IO。
 * @note 闭源库初始化失败可能留下部分资源，进入保留故障状态，不宣称已释放。
 */
static d_err_t xiaole_enc_start_inner(uint32_t generation)
{
    union audio_req req = {0};
    int err;

    if (s_xiaole_ctx.state == XIAOLE_STATE_LISTENING) {
        return D_OK;
    }
    if (s_xiaole_ctx.state != XIAOLE_STATE_STOPPED || s_xiaole_ctx.algorithm_stop_failed ||
        s_xiaole_ctx.shutting_down) return D_ERR_BUSY;

    /* 重复 START 不能改写正在运行的监听会话代次。 */
    spin_lock(&s_xiaole_stop_lock);
    if (++s_encoder_instance == 0U) ++s_encoder_instance;
    s_xiaole_ctx.listening_generation = generation;
    s_xiaole_ctx.state = XIAOLE_STATE_STARTING;
    spin_unlock(&s_xiaole_stop_lock);
    err = lx_aec_init(D_XIAOLE_MPO_DP, (void *)xiaole_wakeup_callback);
    if (err != 0) {
        LOGE(TAG, "lx init failed: %d", err);
        /* 闭源库在初始化出错时可能保留部分资源。 */
        s_xiaole_ctx.algorithm_stop_failed = 1U;
        s_xiaole_ctx.stop_result = D_ERR_IO;
        s_xiaole_ctx.state = XIAOLE_STATE_STOPPING;
        return D_ERR_IO;
    }
    s_xiaole_ctx.algorithm_started = 1U;

    if (xiaole_enc_open() != D_OK) {
        (void)xiaole_enc_stop_inner();
        return D_ERR_IO;
    }

    req.enc.cmd = AUDIO_ENC_OPEN;
    req.enc.channel = 2;
    req.enc.channel_bit_map = BIT(D_XIAOLE_REF_ADC_CHANNEL) | BIT(D_XIAOLE_MIC_ADC_CHANNEL);
    req.enc.volume = D_XIAOLE_MIC_GAIN;
    req.enc.output_buf = NULL;
    req.enc.output_buf_len = D_XIAOLE_ENC_BUF_SIZE;
    req.enc.sample_rate = D_XIAOLE_SAMPLE_RATE;
    req.enc.format = "pcm";
    req.enc.frame_size = D_XIAOLE_SAMPLE_RATE / 100U * 2U * 2U;
    req.enc.sample_source = "mic";
    req.enc.vfs_ops = &s_xiaole_enc_vfs_ops;
    req.enc.msec = 0;

    err = server_request(s_xiaole_ctx.enc_server, AUDIO_REQ_ENC, &req);
    if (err != 0) {
        LOGE(TAG, "enc start failed: %d", err);
        xiaole_enc_stop_inner();
        return D_ERR_IO;
    }

    spin_lock(&s_xiaole_stop_lock);
    if (s_xiaole_ctx.encoder_fault) {
        spin_unlock(&s_xiaole_stop_lock);
        return D_ERR_IO;
    }
    s_xiaole_ctx.wakeup_pending = 0U;
    s_xiaole_ctx.state = XIAOLE_STATE_LISTENING;
    spin_unlock(&s_xiaole_stop_lock);
    LOGI(TAG, "started mic=%u ref=%u sr=%u", (unsigned)D_XIAOLE_MIC_ADC_CHANNEL, (unsigned)D_XIAOLE_REF_ADC_CHANNEL, (unsigned)D_XIAOLE_SAMPLE_RATE);
    d_event_post(EVT_XIAOLE_WAKEUP_STARTED, NULL, 0);
    return D_OK;
}

/**
 * @brief 先关闭编码采样，再等待算法内部任务退出并释放延迟缓冲。
 * @return 已停止或完整收尾返回 D_OK；关闭或算法释放失败返回实际错误。
 * @note 失败保留 STOPPING 及相关资源；算法停止故障需保留至重启。
 */
static d_err_t xiaole_enc_stop_inner(void)
{
    union audio_req req = {0};
    d_err_t result;
    uint16_t released = 0U;

    if (s_xiaole_ctx.state == XIAOLE_STATE_STOPPED) {
        return D_OK;
    }

    spin_lock(&s_xiaole_stop_lock);
    s_xiaole_ctx.state = XIAOLE_STATE_STOPPING;
    s_xiaole_ctx.wakeup_pending = 0U;
    s_xiaole_ctx.wakeup_posting = 0U;
    spin_unlock(&s_xiaole_stop_lock);
    if (s_xiaole_ctx.algorithm_stop_failed) return D_ERR_IO;
    if (s_xiaole_ctx.enc_server != NULL) {
        req.enc.cmd = AUDIO_ENC_CLOSE;
        if (server_request(s_xiaole_ctx.enc_server, AUDIO_REQ_ENC, &req) != 0) {
            LOGE(TAG, "enc close failed; keeping audio resources");
            return D_ERR_IO;
        }
        server_close(s_xiaole_ctx.enc_server);
        s_xiaole_ctx.enc_server = NULL;
    }

    if (s_xiaole_ctx.algorithm_started) {
        result = xiaole_sdk_release_begin();
        if (result == D_OK && lx_aec_free() != 0) result = D_ERR_IO;
        if (result == D_OK) result = xiaole_sdk_release_complete(&released);
        if (result != D_OK) {
            s_xiaole_ctx.algorithm_stop_failed = 1U;
            LOGE(TAG, "lx close failed: %d; retaining memory until reboot", result);
            return result;
        }
        s_xiaole_ctx.algorithm_started = 0U;
    }
    spin_lock(&s_xiaole_stop_lock);
    s_xiaole_ctx.encoder_fault = 0U;
    s_xiaole_ctx.state = XIAOLE_STATE_STOPPED;
    spin_unlock(&s_xiaole_stop_lock);
    d_event_post(EVT_XIAOLE_WAKEUP_STOPPED, NULL, 0);
    LOGI(TAG, "stopped; library buffers released after worker exit: %u", (unsigned)released);
    return D_OK;
}

/**
 * @brief 由工作任务接管当前故障，停止票据在途时交给对应的 STOP_ACK。
 * @note 锁外执行同步关闭。关闭失败保留 STOPPING，由下一次显式停止或待机启动重试。
 */
static void xiaole_recover_encoder(void)
{
    spin_lock(&s_xiaole_stop_lock);
    const uint8_t recover = s_xiaole_ctx.encoder_fault && !s_xiaole_stop.pending &&
        !s_xiaole_ctx.shutting_down && !s_xiaole_ctx.algorithm_stop_failed &&
        (s_xiaole_ctx.state == XIAOLE_STATE_LISTENING || s_xiaole_ctx.state == XIAOLE_STATE_STARTING);
    const uint32_t errors = s_xiaole_ctx.encoder_errors;
    const uint32_t missed = s_xiaole_ctx.recovery_post_failures;
    spin_unlock(&s_xiaole_stop_lock);
    if (!recover) return;
    s_xiaole_ctx.stop_result = xiaole_enc_stop_inner();
    LOGI(TAG, "encoder recovery errors=%u post_fail=%u rc=%d",
         (unsigned)errors, (unsigned)missed, (int)s_xiaole_ctx.stop_result);
}

/**
 * @brief 合并 START 和普通 STOP 的入队成功与任务消费，每个命令只推进一次控制代次。
 * @param[in] consumed 非零表示工作任务取到命令，零表示投递方确认入队成功。
 * @note 调用方持有停止锁。正差为尚未消费的命令数，负差为先行消费后仍未返回的投递数。
 *       差值受队列容量和在途调用数限制。停止票据独立在创建时换代。
 */
static void xiaole_record_control_locked(uint8_t consumed)
{
    if (consumed) {
        if (s_xiaole_ctx.control_balance <= 0) {
            if (!s_xiaole_ctx.is_start_posting && !s_xiaole_ctx.stop_posts_in_flight) {
                return;
            }
            s_xiaole_ctx.control_epoch++;
        }
        s_xiaole_ctx.control_balance--;
    } else {
        if (s_xiaole_ctx.control_balance >= 0) {
            s_xiaole_ctx.control_epoch++;
        }
        s_xiaole_ctx.control_balance++;
    }
}

/**
 * @brief 撤销本次检测的首投或补投资格，保留服务累计统计。
 * @note 工作任务清空私有进度后，在停止锁内解除同代恢复限制。
 */
static void xiaole_clear_detected_notice(void)
{
    s_xiaole_ctx.detected_notice_deferred = 0U;
    s_xiaole_ctx.detected_notice_pending = 0U;
    s_xiaole_ctx.detected_notice_retries_left = 0U;
    spin_lock(&s_xiaole_stop_lock);
    s_xiaole_ctx.is_detected_notice_active = 0U;
    spin_unlock(&s_xiaole_stop_lock);
}

/**
 * @brief 核对停录后的检测通知是否仍属于当前会话。
 * @return 已失效时取消，控制命令投递在途时暂缓，其他情况允许尝试。
 * @note 工作任务在停止锁内一次核对控制代次、票据和监听状态，解锁后才访问事件总线。
 */
static xiaole_notice_eligibility_e xiaole_detected_notice_eligibility(void)
{
    xiaole_notice_eligibility_e result = XIAOLE_NOTICE_READY;
    spin_lock(&s_xiaole_stop_lock);
    if (s_xiaole_ctx.control_epoch != s_xiaole_ctx.detected_notice_control_epoch ||
        s_xiaole_ctx.shutting_down || s_xiaole_ctx.exit_req || s_xiaole_stop.pending ||
        s_xiaole_ctx.encoder_fault || s_xiaole_ctx.algorithm_stop_failed ||
        s_xiaole_ctx.state != XIAOLE_STATE_STOPPED ||
        s_xiaole_ctx.listening_generation != s_xiaole_ctx.detected_notice_generation) {
        result = XIAOLE_NOTICE_CANCEL;
    } else if (s_xiaole_ctx.is_start_posting || s_xiaole_ctx.stop_posts_in_flight) {
        result = XIAOLE_NOTICE_WAIT;
    }
    spin_unlock(&s_xiaole_stop_lock);
    return result;
}

/**
 * @brief 向事件总线尝试一次检测通知，仅队满且仍有预算时安排下一次补投。
 * @note 工作任务在锁外投递，成功时总线复制代次。补投耗尽后，仅当 Qwen 仍具备待机资格、
 *       监听未运行且启动去重期限允许时，才可再次请求监听。
 */
static void xiaole_attempt_detected_post(void)
{
    const uint32_t generation = s_xiaole_ctx.detected_notice_generation;
    const d_err_t result = d_event_try_post(EVT_XIAOLE_WAKEUP_DETECTED, &generation, sizeof(generation));
    s_xiaole_ctx.detected_notice_deferred = 0U;
    if (s_xiaole_ctx.detected_notice_pending && (result == D_OK || result == D_ERR_FULL)) {
        s_xiaole_ctx.detected_post_retries++;
        s_xiaole_ctx.detected_notice_retries_left--;
    }
    if (result == D_OK) {
        if (s_xiaole_ctx.detected_notice_pending) {
            LOGI(TAG, "detected posted gen=%u retries=%u", (unsigned)generation,
                 (unsigned)(XIAOLE_WAKEUP_RETRY_MAX - s_xiaole_ctx.detected_notice_retries_left));
        }
        xiaole_clear_detected_notice();
        return;
    }
    if (result == D_ERR_FULL) {
        if (!s_xiaole_ctx.detected_notice_pending) {
            s_xiaole_ctx.detected_notice_retries_left = XIAOLE_WAKEUP_RETRY_MAX;
        }
        if (s_xiaole_ctx.detected_notice_retries_left != 0U) {
            s_xiaole_ctx.detected_notice_pending = 1U;
            s_xiaole_ctx.detected_notice_next_ms = (uint32_t)timer_get_ms() + XIAOLE_WAKEUP_RETRY_INTERVAL_MS;
            return;
        }
    }
    xiaole_clear_detected_notice();
    s_xiaole_ctx.detected_post_drops++;
    LOGW(TAG, "detected dropped gen=%u rc=%d drops=%u", (unsigned)generation, (int)result,
         (unsigned)s_xiaole_ctx.detected_post_drops);
}

/**
 * @brief 优先处理取消，再按回绕安全的毫秒期限驱动首投或补投。
 * @note 只由工作任务在停录成功或本拍命令处理后调用，不等待、不循环重试。
 */
static void xiaole_retry_detected_notice(void)
{
    if (!s_xiaole_ctx.detected_notice_pending && !s_xiaole_ctx.detected_notice_deferred) return;
    const xiaole_notice_eligibility_e eligibility = xiaole_detected_notice_eligibility();
    if (eligibility == XIAOLE_NOTICE_CANCEL) {
        xiaole_clear_detected_notice();
        return;
    }
    if (eligibility == XIAOLE_NOTICE_WAIT) return;
    if (s_xiaole_ctx.detected_notice_pending &&
        (int32_t)((uint32_t)timer_get_ms() - s_xiaole_ctx.detected_notice_next_ms) < 0) return;
    xiaole_attempt_detected_post();
}

/**
 * @brief 顺序执行启动、停止、唤醒与退出命令。
 * @param[in] cmd XIAOLE_CMD_* 命令。
 * @param[in] generation 监听代次、停止票据或编码器实例编号，按命令区分。
 * @note 停录成功才尝试通知，队满交给任务循环。仅有效 STOP_ACK 撤销通知并确认票据。
 */
static void xiaole_handle_cmd(uint32_t cmd, uint32_t generation)
{
    switch (cmd) {
    case XIAOLE_CMD_START: {
        xiaole_clear_detected_notice();
        spin_lock(&s_xiaole_stop_lock);
        xiaole_record_control_locked(1U);
        const uint8_t skip_delay = s_xiaole_stop.pending || s_xiaole_ctx.shutting_down ||
                                   s_xiaole_ctx.algorithm_stop_failed;
        spin_unlock(&s_xiaole_stop_lock);
        if (skip_delay) break;
        /* 新待机请求只重试一次遗留的编码器关闭，成功后再复核停止票据。 */
        if (s_xiaole_ctx.state == XIAOLE_STATE_STOPPING && s_xiaole_ctx.enc_server) {
            s_xiaole_ctx.stop_result = xiaole_enc_stop_inner();
            if (s_xiaole_ctx.stop_result != D_OK) break;
        }
        os_time_dly(D_XIAOLE_START_DELAY_TICKS);
        spin_lock(&s_xiaole_stop_lock);
        const uint8_t can_start = !s_xiaole_stop.pending;
        spin_unlock(&s_xiaole_stop_lock);
        /* 若在解锁后才封闭，后面的 STOP_ACK 仍在同一任务内顺序排空本次打开。 */
        if (can_start) (void)xiaole_enc_start_inner(generation);
        break;
    }
    case XIAOLE_CMD_STOP:
        xiaole_clear_detected_notice();
        spin_lock(&s_xiaole_stop_lock);
        xiaole_record_control_locked(1U);
        spin_unlock(&s_xiaole_stop_lock);
        s_xiaole_ctx.stop_result = xiaole_enc_stop_inner();
        break;
    case XIAOLE_CMD_STOP_ACK: {
        spin_lock(&s_xiaole_stop_lock);
        const uint8_t can_complete = s_xiaole_stop.pending && generation == s_xiaole_stop.requested &&
                                     generation != s_xiaole_stop.completed;
        spin_unlock(&s_xiaole_stop_lock);
        if (!can_complete) break;
        xiaole_clear_detected_notice();
        s_xiaole_ctx.stop_result = xiaole_enc_stop_inner();
        spin_lock(&s_xiaole_stop_lock);
        s_xiaole_ctx.checked_result = s_xiaole_ctx.stop_result;
        d_audio_stop_ticket_complete(&s_xiaole_stop, generation);
        spin_unlock(&s_xiaole_stop_lock);
        break;
    }
    case XIAOLE_CMD_ENC_ERR:
        /* 命令只负责唤醒；任务统一复核当前故障，迟到的旧命令不能关闭健康实例。 */
        break;
    case XIAOLE_CMD_WAKEUP: {
        spin_lock(&s_xiaole_stop_lock);
        const uint8_t detected = (s_xiaole_ctx.wakeup_pending || s_xiaole_ctx.wakeup_posting) &&
            s_xiaole_ctx.state == XIAOLE_STATE_LISTENING && !s_xiaole_ctx.encoder_fault &&
            !s_xiaole_ctx.shutting_down && !s_xiaole_stop.pending &&
            generation == s_xiaole_ctx.listening_generation;
        const uint32_t callback_ms = s_xiaole_ctx.wakeup_callback_ms;
        const uint32_t epoch = s_xiaole_ctx.wakeup_control_epoch;
        if (detected) {
            s_xiaole_ctx.is_detected_notice_active = 1U;
            s_xiaole_ctx.state = XIAOLE_STATE_STOPPING;
            s_xiaole_ctx.wakeup_posting = 0U;
        }
        spin_unlock(&s_xiaole_stop_lock);
        if (detected) {
            uint32_t worker_ms = (uint32_t)timer_get_ms();
            uint32_t stop_start_ms;
            uint32_t stopped_ms;

            LOGI(TAG, "wakeup detected T1 gen=%u t_ms=%u T0_ms=%u cb_to_worker_ms=%u",
                 (unsigned)generation, (unsigned)worker_ms, (unsigned)callback_ms,
                 (unsigned)(worker_ms - callback_ms));
            /* 仅计停止调用，排除前一条日志和后续事件投递。 */
            stop_start_ms = (uint32_t)timer_get_ms();
            s_xiaole_ctx.stop_result = xiaole_enc_stop_inner();
            stopped_ms = (uint32_t)timer_get_ms();
            if (s_xiaole_ctx.stop_result == D_OK) {
                s_xiaole_ctx.detected_notice_generation = generation;
                s_xiaole_ctx.detected_notice_control_epoch = epoch;
                s_xiaole_ctx.detected_notice_deferred = 1U;
                xiaole_retry_detected_notice();
            } else {
                xiaole_clear_detected_notice();
                d_event_post(EVT_XIAOLE_WAKEUP_ERROR, NULL, 0);
            }
            LOGI(TAG, "T2 stop gen=%u t_ms=%u elapsed_ms=%u rc=%d",
                 (unsigned)generation, (unsigned)stopped_ms,
                 (unsigned)(stopped_ms - stop_start_ms), (int)s_xiaole_ctx.stop_result);
        }
        break;
    }
    case XIAOLE_CMD_EXIT:
        xiaole_clear_detected_notice();
        s_xiaole_ctx.stop_result = xiaole_enc_stop_inner();
        if (s_xiaole_ctx.stop_result == D_OK) s_xiaole_ctx.exit_req = 1U;
        break;
    default:
        break;
    }
}

/**
 * @brief 持续消费小乐命令，退出前执行最后一次停止。
 * @param[in] priv 任务兼容参数，本实现不使用。
 * @note 队列命令优先于检测补投，收到停止确认或退出命令时无需等到补投期限。
 */
static void xiaole_wakeup_task(void *priv)
{
    int msg[8];
    uint32_t cmd;
    int err;

    (void)priv;
    LOGI(TAG, "task start");
    while (s_xiaole_ctx.exit_req == 0U) {
        /* 满队时也要复核故障锁存，覆盖队内仅有 SDK 内部事件的情况。 */
        const int ticks = (s_xiaole_ctx.detected_notice_pending || s_xiaole_ctx.detected_notice_deferred)
            ? XIAOLE_WAKEUP_RETRY_TICKS : XIAOLE_FAULT_POLL_TICKS;
        err = __os_taskq_pend(msg, ARRAY_SIZE(msg), ticks);
        if ((err == OS_TASKQ) && (msg[0] == Q_USER)) {
            cmd = (uint32_t)msg[1];
            xiaole_handle_cmd(cmd, (uint32_t)msg[2]);
        }
        xiaole_retry_detected_notice();
        xiaole_recover_encoder();
    }

    xiaole_clear_detected_notice();
    xiaole_enc_stop_inner();
    s_xiaole_ctx.task_pid = 0;
    LOGI(TAG, "task exit");
}

/**
 * @brief 向小乐工作队列提交命令与对应编号，回调命令的失败由调用方计数。
 * @param[in] cmd 目标命令。
 * @param[in] generation 命令对应的会话代次、停止票据或编码器实例编号。
 * @return 投递成功返回 D_OK；未初始化返回 D_ERR_NOT_READY；队列满返回 D_ERR_FULL。
 */
static d_err_t xiaole_wakeup_post_cmd(uint32_t cmd, uint32_t generation)
{
    if (s_xiaole_ctx.is_initialized == 0U) {
        return D_ERR_NOT_READY;
    }

    if (os_taskq_post("xiaole_wakeup", 2, (int)cmd, (int)generation) != 0) {
        if (cmd != XIAOLE_CMD_WAKEUP && cmd != XIAOLE_CMD_ENC_ERR)
            LOGW(TAG, "post cmd failed: %u", (unsigned)cmd);
        return D_ERR_FULL;
    }
    return D_OK;
}

/** @brief 创建小乐唤醒工作任务；完整合同见 xiaole_wakeup.h。 */
d_err_t xiaole_wakeup_init(void)
{
    if (s_xiaole_ctx.is_initialized != 0U) {
        return D_OK;
    }

    memset(&s_xiaole_ctx, 0, sizeof(s_xiaole_ctx));
    s_xiaole_ctx.state = XIAOLE_STATE_STOPPED;

    if (thread_fork("xiaole_wakeup", D_XIAOLE_TASK_PRIO, D_XIAOLE_TASK_STACK, D_XIAOLE_TASK_Q_SIZE, &s_xiaole_ctx.task_pid, xiaole_wakeup_task, NULL) != OS_NO_ERR) {
        memset(&s_xiaole_ctx, 0, sizeof(s_xiaole_ctx));
        return D_ERR_IO;
    }

    s_xiaole_ctx.is_initialized = 1U;
    LOGI(TAG, "init done");
    return D_OK;
}

/** @brief 受检停止后退出并等待工作任务；完整合同见 xiaole_wakeup.h。 */
void xiaole_wakeup_deinit(void)
{
    if (s_xiaole_ctx.is_initialized == 0U) {
        return;
    }

    spin_lock(&s_xiaole_stop_lock);
    s_xiaole_ctx.shutting_down = 1U;
    s_xiaole_ctx.control_epoch++;
    spin_unlock(&s_xiaole_stop_lock);
    const d_err_t stopped = xiaole_wakeup_stop_wait(2000U);
    spin_lock(&s_xiaole_stop_lock);
    const uint8_t can_exit = stopped == D_OK && !s_xiaole_stop.pending &&
        !s_xiaole_ctx.stop_posts_in_flight && !s_xiaole_ctx.stop_admission_closed;
    if (can_exit) s_xiaole_ctx.stop_admission_closed = 1U;
    spin_unlock(&s_xiaole_stop_lock);
    if (!can_exit) {
        LOGE(TAG, "deinit incomplete; keeping worker and resources");
        return;
    }
    if (xiaole_wakeup_post_cmd(XIAOLE_CMD_EXIT, 0U) != D_OK) {
        spin_lock(&s_xiaole_stop_lock);
        s_xiaole_ctx.stop_admission_closed = 0U;
        spin_unlock(&s_xiaole_stop_lock);
        LOGE(TAG, "exit post failed; keeping worker for shutdown retry");
        return;
    }
    if (s_xiaole_ctx.task_pid != 0) {
        thread_kill(&s_xiaole_ctx.task_pid, KILL_WAIT);
        s_xiaole_ctx.task_pid = 0;
    }
    spin_lock(&s_xiaole_stop_lock);
    /* 保留递增编号，重新初始化后到达的旧轮询不能命中新事务。 */
    memset(&s_xiaole_ctx, 0, sizeof(s_xiaole_ctx));
    spin_unlock(&s_xiaole_stop_lock);
}

/** @brief 合并同代待机恢复或提交监听启动命令；完整合同见 xiaole_wakeup.h。 */
d_err_t xiaole_wakeup_start(uint32_t generation)
{
    spin_lock(&s_xiaole_stop_lock);
    if (s_xiaole_ctx.shutting_down || s_xiaole_ctx.algorithm_stop_failed ||
        s_xiaole_stop.pending || s_xiaole_ctx.is_start_posting) {
        spin_unlock(&s_xiaole_stop_lock);
        return D_ERR_BUSY;
    }
    /* 停录期间运行视图已为零。同代待机恢复合并到本次检测，避免排队的 START 撤销通知。 */
    if (generation == s_xiaole_ctx.listening_generation && !s_xiaole_ctx.encoder_fault &&
        s_xiaole_ctx.wakeup_control_epoch == s_xiaole_ctx.control_epoch &&
        (s_xiaole_ctx.wakeup_posting || s_xiaole_ctx.wakeup_pending || s_xiaole_ctx.is_detected_notice_active)) {
        spin_unlock(&s_xiaole_stop_lock);
        return D_OK;
    }
    s_xiaole_ctx.is_start_posting = 1U;
    spin_unlock(&s_xiaole_stop_lock);
    const d_err_t result = xiaole_wakeup_post_cmd(XIAOLE_CMD_START, generation);
    spin_lock(&s_xiaole_stop_lock);
    if (result == D_OK) {
        xiaole_record_control_locked(0U);
    }
    s_xiaole_ctx.is_start_posting = 0U;
    spin_unlock(&s_xiaole_stop_lock);
    return result;
}

/** @brief 非阻塞投递停止监听命令；完整合同见 xiaole_wakeup.h。 */
d_err_t xiaole_wakeup_stop(void)
{
    spin_lock(&s_xiaole_stop_lock);
    if (!s_xiaole_ctx.is_initialized || s_xiaole_ctx.shutting_down) {
        spin_unlock(&s_xiaole_stop_lock);
        return D_ERR_NOT_READY;
    }
    s_xiaole_ctx.stop_posts_in_flight++;
    spin_unlock(&s_xiaole_stop_lock);
    const d_err_t result = xiaole_wakeup_post_cmd(XIAOLE_CMD_STOP, 0U);
    spin_lock(&s_xiaole_stop_lock);
    if (result == D_OK) {
        xiaole_record_control_locked(0U);
    }
    s_xiaole_ctx.stop_posts_in_flight--;
    spin_unlock(&s_xiaole_stop_lock);
    return result;
}

/** @brief 提交或加入受检停止事务；完整合同见 xiaole_wakeup.h。 */
d_err_t xiaole_wakeup_stop_begin(uint32_t *ticket)
{
    if (!ticket) return D_ERR_INVALID_ARG;
    *ticket = 0U;
    spin_lock(&s_xiaole_stop_lock);
    if (!s_xiaole_ctx.is_initialized || s_xiaole_ctx.stop_admission_closed) {
        spin_unlock(&s_xiaole_stop_lock);
        return D_ERR_NOT_READY;
    }
    if (!s_xiaole_stop.pending) {
        s_xiaole_ctx.control_epoch++;
    }
    const uint32_t sequence = d_audio_stop_ticket_begin(&s_xiaole_stop);
    if (s_xiaole_ctx.is_start_posting || s_xiaole_ctx.stop_posts_in_flight) {
        spin_unlock(&s_xiaole_stop_lock);
        return D_ERR_BUSY;
    }
    if (s_xiaole_stop.submitted) {
        *ticket = sequence;
        spin_unlock(&s_xiaole_stop_lock);
        return D_OK;
    }
    s_xiaole_ctx.stop_posts_in_flight++;
    spin_unlock(&s_xiaole_stop_lock);
    const d_err_t result = xiaole_wakeup_post_cmd(XIAOLE_CMD_STOP_ACK, sequence);
    spin_lock(&s_xiaole_stop_lock);
    s_xiaole_ctx.stop_posts_in_flight--;
    if (result == D_OK) {
        d_audio_stop_ticket_submitted(&s_xiaole_stop);
        *ticket = sequence;
    }
    spin_unlock(&s_xiaole_stop_lock);
    return result;
}

/** @brief 在同一临界区结算匹配票据与停麦结果；完整合同见 xiaole_wakeup.h。 */
d_err_t xiaole_wakeup_stop_poll(uint32_t ticket, uint8_t *ready)
{
    if (!ready) return D_ERR_INVALID_ARG;
    *ready = 0U;
    if (!ticket) return D_ERR_INVALID_ARG;
    d_err_t result = D_OK;
    spin_lock(&s_xiaole_stop_lock);
    if (!s_xiaole_stop.pending || ticket != s_xiaole_stop.requested) {
        result = D_ERR_NOT_FOUND;
    } else if (d_audio_stop_ticket_ready(&s_xiaole_stop)) {
        result = s_xiaole_ctx.checked_result;
        *ready = result == D_OK;
        d_audio_stop_ticket_finish(&s_xiaole_stop);
    }
    spin_unlock(&s_xiaole_stop_lock);
    return result;
}

/** @brief 后台等待同一停止事务，超时后保留票据；完整合同见 xiaole_wakeup.h。 */
d_err_t xiaole_wakeup_stop_wait(uint32_t timeout_ms)
{
    uint32_t ticket = 0U;
    uint8_t ready;
    if (!s_xiaole_ctx.is_initialized) return D_OK;
    if (!timeout_ms) return D_ERR_INVALID_ARG;
    const uint32_t start_ms = timer_get_ms();
    do {
        if (!ticket) {
            d_err_t result = xiaole_wakeup_stop_begin(&ticket);
            if (result != D_OK && result != D_ERR_BUSY) return result;
        }
        if (ticket) {
            d_err_t result = xiaole_wakeup_stop_poll(ticket, &ready);
            if (result != D_OK || ready) return result;
        }
        os_time_dly(1);
    } while ((uint32_t)(timer_get_ms() - start_ms) < timeout_ms);
    return D_ERR_TIMEOUT;
}

/** @brief 核对监听阶段和编码器故障锁存；完整合同见 xiaole_wakeup.h。 */
int xiaole_wakeup_is_running(void)
{
    spin_lock(&s_xiaole_stop_lock);
    const int running = !s_xiaole_ctx.encoder_fault &&
        (s_xiaole_ctx.state == XIAOLE_STATE_STARTING || s_xiaole_ctx.state == XIAOLE_STATE_LISTENING);
    spin_unlock(&s_xiaole_stop_lock);
    return running;
}

#endif /* D_FEATURE_XIAOLE_WAKEUP */

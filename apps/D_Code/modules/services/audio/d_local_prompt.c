/** @file d_local_prompt.c @brief 按优先级持有提示音资源，并确认停止与音量交接。 */
#include "config/app_config.h"
#if D_LOCAL_PROMPT_ENABLE
#include "d_local_prompt.h"
#include "d_local_prompt_decoder.h"
#include "d_device_volume.h"
#include "framework/d_log.h"
#include "system/includes.h"
#include "os/os_api.h"
#include "system/spinlock.h"
#include <string.h>

/* 公开请求可能来自另一核；回调与 I/O 均不在此锁内执行。 */
static DEFINE_SPINLOCK(s_prompt_lock);

#define D_LOCAL_PROMPT_WAIT_MS 30000U
#define D_LOCAL_PROMPT_STOP_MS 1500U
#define D_LOCAL_PROMPT_ALARM_MS 300000U
#define D_LOCAL_PROMPT_HANDOFF_MS 10000U
/* 内部占用标识，不是公开来源，禁止用作 s_sources 下标。 */
#define D_LOCAL_PROMPT_DAC_WARMUP ((uint8_t)D_LOCAL_PROMPT_SOURCE_COUNT)
typedef struct {
    d_local_prompt_snapshot_t state;
    uint32_t created_ms;
    uint32_t started_ms;
    uint32_t canceled_event;
    uint32_t playing_event;
    uint32_t volume_request;
    uint32_t volume_completed;
    d_err_t volume_error;
    d_err_t media_volume_error;
    int task_pid;
    uint8_t volume;
    uint8_t target_volume;
    uint8_t attempted;
    uint8_t stop_requested;
    uint8_t stop_failed;
    uint8_t wake_stop_retry;    /**< 本次显式重试待执行或执行中，完成前保留失败标记。 */
    uint8_t wake_stop_reported; /**< 当前停止错误已通过同票据关闭接口返回。 */
    uint8_t volume_expired;
    uint8_t volume_is_alert;
    uint8_t alert_volume;
    uint8_t alert_backend_ready;
    uint8_t active_source;
    uint8_t decoder_owned;
    uint8_t decoder_started;
    uint8_t dac_warmup_requested;
    uint8_t dac_warmup_attempted;
} d_local_prompt_context_t;
static d_local_prompt_context_t s_prompt;
static uint8_t (*s_foreground_probe)(void);
static uint32_t s_foreground_holds;
typedef struct {
    d_local_prompt_request_t request;
    uint32_t canceled_generation;
    d_err_t error;
    uint8_t wanted;
    uint8_t pending;
} d_local_prompt_slot_t;
static d_local_prompt_slot_t s_sources[D_LOCAL_PROMPT_SOURCE_COUNT];
static const d_local_prompt_handoff_t *s_alarm_handoff;
static struct {
    uint32_t token;
    uint32_t next_token;
    d_local_prompt_request_t request;
    d_err_t error;
    uint8_t handoff_sent;
    uint8_t volume_sent;
    uint8_t release_sent;
    uint8_t start_issued;
    uint8_t releasing;
} s_alert_owner;
static d_err_t d_local_prompt_apply_volume_kind(uint8_t percent, uint32_t timeout_ms, uint8_t alert);
static void d_local_prompt_process_alert(void);

/**
 * @brief 按半区间规则比较环形代次先后。
 * @param[in] left 待比较代次。
 * @param[in] right 参考代次。
 * @return left 严格新于 right 时返回非零。
 */
static uint8_t d_local_prompt_after(uint32_t left, uint32_t right)
{
    return left != right && (uint32_t)(left - right) < 0x80000000U;
}

/**
 * @brief 核对闹铃所有者的事件及代次是否仍对应当前来源槽。
 * @param[in] source 待检查的试听或闹铃来源。
 * @return 来源、事件和代次全部匹配时返回非零。
 * @note 调用者持有 s_prompt_lock。
 */
static uint8_t d_local_prompt_alert_request_current_locked(d_local_prompt_source_e source)
{
    const d_local_prompt_request_t *request = &s_alert_owner.request;
    const d_local_prompt_slot_t *slot;
    if (!s_alert_owner.token || source < D_LOCAL_PROMPT_PREVIEW ||
        source >= D_LOCAL_PROMPT_SOURCE_COUNT || source != request->source) return 0U;
    slot = &s_sources[source];
    return slot->request.generation == request->generation &&
        slot->request.event_id == request->event_id;
}

/**
 * @brief 服务就绪时尝试唤醒提示音任务。
 * @note 队列满不会丢弃已保存意图，20 ms 队列超时继续核对。
 */
static void d_local_prompt_wake(void)
{
    /* 队列满不丢弃意图，20 ms 任务队列超时会继续核对状态。 */
    if (s_prompt.state.ready) (void)os_taskq_post("local_prompt", 1, 1);
}

#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
static struct {
    uint32_t ticket;
    uint32_t created_ms;
    uint8_t (*valid)(uint32_t);
    uint8_t pending;
    uint8_t sealed;
    uint8_t starting;      /**< OPEN 后已授权同步 START，调用尚未返回。 */
    uint8_t volume;
    uint32_t released_ms; /**< 本票据完成释放或确认跳过的 T7 时刻。 */
    uint32_t submitted_ms; /**< 同步 START 的提交时刻，跨毫秒回绕按无符号差值计算。 */
} s_wakeup;

/**
 * @brief 查询待处理命令或已保留的解码器。
 * @return 持有提示音锁时，排队、打开、播放、停止及失败保留均返回非零。
 */
static uint8_t d_local_prompt_wakeup_busy_locked(void)
{
    return s_wakeup.pending || (s_prompt.decoder_owned && s_prompt.active_source == D_LOCAL_PROMPT_WAKEUP);
}

/** @brief 在提示音锁内撤销排队及打开许可，保留 STOP 失败证据。 */
static void d_local_prompt_wakeup_revoke_locked(void)
{
    s_wakeup.sealed = 1U;
    if (s_prompt.decoder_owned && s_prompt.active_source == D_LOCAL_PROMPT_WAKEUP)
        s_prompt.stop_requested = 1U;
}

/**
 * @brief 检查唯一授权的前台位、告警优先级和媒体音量事务。
 * @return 仅在提示音锁内调用，前台独占且允许起播时返回非零。
 */
static uint8_t d_local_prompt_wakeup_allowed_locked(void)
{
    return s_prompt.state.ready && !s_prompt.state.quiescing && s_foreground_holds == 1U &&
           !s_sources[D_LOCAL_PROMPT_ALARM].wanted && !s_alert_owner.token &&
           !s_prompt.stop_failed && s_prompt.media_volume_error == D_OK &&
           s_prompt.volume_request == s_prompt.volume_completed;
}

/**
 * @brief 在提示音锁外读取媒体后端已确认的音量。
 * @return 静音、正在调整或后端不可用时返回零。
 */
static uint8_t d_local_prompt_wakeup_volume(void)
{
    d_device_volume_snapshot_t volume;
    d_device_volume_get_snapshot(&volume);
    if (!volume.can_request || !volume.is_confirmed || volume.is_pending || volume.is_in_progress)
        return 0U;
    return volume.volume_percent;
}

/** @brief 在前台交接完成后消费一次短音票据，完整合同见 d_local_prompt.h。 */
d_err_t d_local_prompt_wakeup_submit(uint32_t ticket, uint32_t created_ms, uint8_t (*valid)(uint32_t))
{
    uint8_t volume;
    d_err_t result = D_OK;
    if (!ticket || !valid) return D_ERR_INVALID_ARG;
    volume = d_local_prompt_wakeup_volume();
    if (!valid(ticket)) return D_ERR_BUSY;
    spin_lock(&s_prompt_lock);
    if (d_local_prompt_wakeup_busy_locked() ||
        (s_wakeup.ticket && !d_local_prompt_after(ticket, s_wakeup.ticket))) {
        spin_unlock(&s_prompt_lock);
        return D_ERR_BUSY;
    }
    s_wakeup.ticket = ticket;
    if (!d_local_prompt_wakeup_allowed_locked()) result = D_ERR_BUSY;
    else if (s_prompt.decoder_owned && s_prompt.active_source != D_LOCAL_PROMPT_DAC_WARMUP)
        result = D_ERR_BUSY;
    else if (!volume || s_prompt.decoder_owned) result = D_ERR_NOT_READY;
    else if ((uint32_t)(timer_get_ms() - created_ms) >= D_LOCAL_PROMPT_WAKEUP_WINDOW_MS) result = D_ERR_TIMEOUT;
    uint32_t now_ms = timer_get_ms();
    s_wakeup.released_ms = result == D_OK ? 0U : now_ms;
    if (result == D_OK) {
        s_wakeup.volume = volume;
        s_wakeup.created_ms = created_ms;
        s_wakeup.valid = valid;
        s_wakeup.sealed = 0U;
        s_wakeup.pending = 1U;
    }
    spin_unlock(&s_prompt_lock);
    if (result == D_OK) d_local_prompt_wake();
    else LOGI("PROMPT", "T7 skipped ticket=%u t_ms=%u rc=%d", (unsigned)ticket, (unsigned)now_ms, result);
    return result;
}

/** @brief 封闭启动后等待同一工作任务收尾，完整合同见 d_local_prompt.h。 */
d_err_t d_local_prompt_wakeup_close(uint32_t ticket, uint8_t cancel, uint32_t timeout_ms)
{
    uint32_t start = timer_get_ms();
    spin_lock(&s_prompt_lock);
    if (ticket && ticket == s_wakeup.ticket) {
        s_wakeup.sealed = 1U;
        if (cancel) d_local_prompt_wakeup_revoke_locked();
        /* 同一轮等待只观察结果。下一次带票据的显式等待才允许再试一次。 */
        if (timeout_ms && s_prompt.decoder_owned && s_prompt.active_source == D_LOCAL_PROMPT_WAKEUP &&
            s_prompt.stop_failed && s_prompt.wake_stop_reported) {
            s_prompt.wake_stop_retry = 1U;
            s_prompt.stop_requested = 1U;
        }
    }
    spin_unlock(&s_prompt_lock);
    if (ticket) d_local_prompt_wake();
    for (;;) {
        uint8_t busy, failed;
        spin_lock(&s_prompt_lock);
        busy = d_local_prompt_wakeup_busy_locked();
        failed = s_prompt.stop_failed && !s_prompt.wake_stop_retry;
        if (busy && failed && ticket && ticket == s_wakeup.ticket && timeout_ms)
            s_prompt.wake_stop_reported = 1U;
        spin_unlock(&s_prompt_lock);
        if (!busy) return D_OK;
        if (failed) return D_ERR_IO;
        if ((uint32_t)(timer_get_ms() - start) >= timeout_ms) return D_ERR_TIMEOUT;
        os_time_dly(1);
    }
}

/**
 * @brief 在提交 OPEN 前及 OPEN 返回后核对本次启动权限。
 * @param[in] generation 已独占解码器的播放代次。
 * @param[in] submit 非零表示本次检查是同步 START 的最终准入点。
 * @return 仍允许播放返回 D_OK，过期或已撤销则交还已打开的解码器。
 */
static d_err_t d_local_prompt_wakeup_check(uint32_t generation, uint8_t submit)
{
    uint8_t allowed = s_wakeup.valid(s_wakeup.ticket) &&
                      d_local_prompt_wakeup_volume() == s_wakeup.volume;
    spin_lock(&s_prompt_lock);
    uint32_t now_ms = timer_get_ms();
    allowed = allowed && d_local_prompt_wakeup_allowed_locked() && !s_wakeup.sealed &&
              !s_prompt.stop_requested && generation == s_prompt.state.generation &&
              (uint32_t)(now_ms - s_wakeup.created_ms) < D_LOCAL_PROMPT_WAKEUP_WINDOW_MS;
    if (allowed && submit) {
        s_wakeup.starting = 1U;
        s_wakeup.submitted_ms = now_ms;
        s_prompt.started_ms = s_wakeup.submitted_ms;
    }
    spin_unlock(&s_prompt_lock);
    return allowed ? D_OK : D_ERR_BUSY;
}

/**
 * @brief OPEN 后锁定本次启动资格并记录同步请求边界。
 * @param[in] generation 当前解码器代次。
 * @return 授权成功返回 D_OK，撤销、过期或音量变化返回 D_ERR_BUSY。
 * @note 授权后发生的取消由提示音任务在 START 返回时收尾，期间继续持有解码器。
 */
static d_err_t d_local_prompt_wakeup_permit(uint32_t generation)
{
    d_err_t result = d_local_prompt_wakeup_check(generation, 0U);
    if (result != D_OK) return result;
    LOGI("PROMPT", "T5 start_submit ticket=%u gen=%u t_ms=%u pending_final_check=1", (unsigned)s_wakeup.ticket,
         (unsigned)generation, (unsigned)timer_get_ms());
    /* 日志输出也可能阻塞，输出后再判时效并从实际提交点计时。 */
    return d_local_prompt_wakeup_check(generation, 1U);
}
#endif

/**
 * @brief 在锁外执行已注册的前台忙碌探针。
 * @return 探针结果；未注册时返回 0。
 */
static uint8_t d_local_prompt_foreground_busy(void)
{
    uint8_t (*probe)(void);
    spin_lock(&s_prompt_lock);
    probe = s_foreground_probe;
    spin_unlock(&s_prompt_lock);
    return probe != NULL ? probe() : 0U;
}

/**
 * @brief 注册用于检查上层音频忙碌状态的探针。；完整合同见 d_local_prompt.h。
 */
d_err_t d_local_prompt_register_foreground_probe(uint8_t (*probe)(void))
{
    if (probe == NULL) return D_ERR_INVALID_ARG;
    spin_lock(&s_prompt_lock);
    if (s_foreground_probe != NULL && s_foreground_probe != probe) { spin_unlock(&s_prompt_lock); return D_ERR_BUSY; }
    s_foreground_probe = probe;
    spin_unlock(&s_prompt_lock);
    return D_OK;
}

/**
 * @brief 在解码 OPEN 后再次核对播放代次、取消意图与期限。
 * @param[in] generation 解码器准备启动的播放代次。
 * @return 允许 START 返回 D_OK；取消或冲突返回 D_ERR_BUSY；过期返回 D_ERR_TIMEOUT；其他错误透传所有者状态。
 */
static d_err_t d_local_prompt_start_permitted(uint32_t generation)
{
    uint32_t now = (uint32_t)timer_get_ms();
    d_err_t result = D_OK;
    spin_lock(&s_prompt_lock);
    if (generation != s_prompt.state.generation || !s_prompt.decoder_owned ||
        s_prompt.stop_requested || s_prompt.state.quiescing) result = D_ERR_BUSY;
    else if (s_prompt.active_source == D_LOCAL_PROMPT_POMODORO) {
        if (s_prompt.state.foreground || s_prompt.playing_event != s_prompt.state.event_id) result = D_ERR_BUSY;
        else if ((uint32_t)(now - s_prompt.created_ms) >= D_LOCAL_PROMPT_WAIT_MS) result = D_ERR_TIMEOUT;
    } else if (s_prompt.active_source == D_LOCAL_PROMPT_PREVIEW ||
               s_prompt.active_source == D_LOCAL_PROMPT_ALARM) {
        d_local_prompt_request_t *request = &s_alert_owner.request;
        d_local_prompt_slot_t *slot = &s_sources[s_prompt.active_source];
        if (!s_alert_owner.token || !slot->wanted || slot->request.generation != request->generation ||
            (s_prompt.active_source == D_LOCAL_PROMPT_PREVIEW && s_prompt.state.foreground)) result = D_ERR_BUSY;
        else if (s_alert_owner.error != D_OK) result = s_alert_owner.error;
        else if ((uint32_t)(now - request->created_ms) >=
            (request->source == D_LOCAL_PROMPT_ALARM ? D_LOCAL_PROMPT_HANDOFF_MS : 2000U)) result = D_ERR_TIMEOUT;
    } else result = D_ERR_BUSY;
    spin_unlock(&s_prompt_lock);
    return result;
}

/**
 * @brief 记录 START 真实结果，并复查是否需立即停止。
 * @param[in] generation 已提交启动的播放代次。
 * @param[in] result 解码器启动返回值。
 * @note 已启动后发生取消仍记录真实 started 状态，直到 STOP 确认才解除资源占用。
 */
static void d_local_prompt_start_completed(uint32_t generation, d_err_t result)
{
    uint8_t started = result == D_OK;
    d_err_t permitted = d_local_prompt_start_permitted(generation);
    uint32_t now = (uint32_t)timer_get_ms();
    uint8_t canceled;
    if (result == D_OK) result = permitted;
    canceled = result == D_ERR_BUSY && permitted == D_ERR_BUSY;
    spin_lock(&s_prompt_lock);
    s_prompt.decoder_started = started;
    if (started) s_prompt.started_ms = now;
    if (result != D_OK) s_prompt.stop_requested = 1U;
    if (s_prompt.active_source == D_LOCAL_PROMPT_POMODORO) s_prompt.state.error = canceled ? D_OK : result;
    else if (result != D_OK && !canceled) {
        s_alert_owner.error = result;
        if (d_local_prompt_alert_request_current_locked(s_prompt.active_source)) {
            s_sources[s_prompt.active_source].error = result;
            s_sources[s_prompt.active_source].pending = 0U;
        }
    }
    spin_unlock(&s_prompt_lock);
}

#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
/** @brief 提示音任务原子地将排队占用移交给解码器，锁外执行硬件调用和资格查询。 */
static void d_local_prompt_process_wakeup(void)
{
    uint32_t generation, ticket;
    d_err_t result;
    spin_lock(&s_prompt_lock);
    if (!s_wakeup.pending) {
        uint8_t active = s_prompt.decoder_owned && s_prompt.active_source == D_LOCAL_PROMPT_WAKEUP;
        spin_unlock(&s_prompt_lock);
        if (active && !s_wakeup.valid(s_wakeup.ticket)) {
            spin_lock(&s_prompt_lock);
            d_local_prompt_wakeup_revoke_locked();
            spin_unlock(&s_prompt_lock);
        }
        return;
    }
    ticket = s_wakeup.ticket;
    s_wakeup.pending = 0U;
    if (s_wakeup.sealed || !d_local_prompt_wakeup_allowed_locked() || s_prompt.decoder_owned ||
        (uint32_t)(timer_get_ms() - s_wakeup.created_ms) >= D_LOCAL_PROMPT_WAKEUP_WINDOW_MS) {
        uint32_t skipped_ms = timer_get_ms();
        s_wakeup.released_ms = skipped_ms;
        spin_unlock(&s_prompt_lock);
        LOGI("PROMPT", "T7 skipped ticket=%u t_ms=%u reason=revoked_or_expired",
             (unsigned)ticket, (unsigned)skipped_ms);
        return;
    }
    if (++s_prompt.state.generation == 0U) ++s_prompt.state.generation;
    generation = s_prompt.state.generation;
    s_prompt.active_source = D_LOCAL_PROMPT_WAKEUP;
    s_prompt.decoder_owned = 1U;
    s_prompt.decoder_started = 0U;
    s_prompt.stop_requested = 0U;
    spin_unlock(&s_prompt_lock);

    result = d_local_prompt_wakeup_check(generation, 0U);
    if (result == D_OK)
        result = d_local_prompt_decoder_start_checked(generation, s_wakeup.volume,
                                                       D_PROMPT_PCM_WAKEUP, d_local_prompt_wakeup_permit);
    uint32_t ack_ms = timer_get_ms();
    /* 同步调用可能跨越整段短音。返回后不再套用提交期限，须重新确认占用与静音。 */
    uint8_t valid = result == D_OK && s_wakeup.valid(ticket) &&
                    d_local_prompt_wakeup_volume() == s_wakeup.volume;
    spin_lock(&s_prompt_lock);
    uint8_t submitted = s_wakeup.starting;
    s_wakeup.starting = 0U;
    if (!valid || !d_local_prompt_wakeup_allowed_locked()) s_prompt.stop_requested = 1U;
    s_prompt.decoder_started = result == D_OK && !s_prompt.stop_requested;
    spin_unlock(&s_prompt_lock);
    if (submitted) {
        LOGI("PROMPT", "T5 start_ack ticket=%u gen=%u t_ms=%u submit_ms=%u start_cost_ms=%u rc=%d",
             (unsigned)ticket, (unsigned)generation, (unsigned)ack_ms,
             (unsigned)s_wakeup.submitted_ms, (unsigned)(ack_ms - s_wakeup.submitted_ms), result);
    } else {
        LOGI("PROMPT", "T5 start_skipped ticket=%u gen=%u t_ms=%u start_sent=0 rc=%d",
             (unsigned)ticket, (unsigned)generation, (unsigned)ack_ms, result);
    }
}
#endif

/**
 * @brief 按取消、前台占用、期限或解码事件执行受检停止。
 * @note STOP 失败保留 decoder_owned 并发布错误；清理成功只证明静音，不证明播放成功。
 */
static void d_local_prompt_process_stop(void)
{
    uint8_t stop;
    d_err_t result;
    spin_lock(&s_prompt_lock);
    stop = s_prompt.decoder_owned && (!s_prompt.stop_failed || s_prompt.wake_stop_retry) &&
        (s_prompt.stop_requested || (s_prompt.state.foreground && s_prompt.active_source != D_LOCAL_PROMPT_ALARM &&
         s_prompt.active_source != D_LOCAL_PROMPT_WAKEUP) ||
         s_prompt.state.quiescing || (uint32_t)((uint32_t)timer_get_ms() - s_prompt.started_ms) >=
         (s_prompt.active_source == D_LOCAL_PROMPT_ALARM ? D_LOCAL_PROMPT_ALARM_MS : D_LOCAL_PROMPT_STOP_MS));
    spin_unlock(&s_prompt_lock);
    if (!stop && !d_local_prompt_decoder_finished()) return;
    spin_lock(&s_prompt_lock);
    stop = s_prompt.decoder_owned && (!s_prompt.stop_failed || s_prompt.wake_stop_retry);
    spin_unlock(&s_prompt_lock);
    if (!stop) return;
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
    uint32_t stop_ms = timer_get_ms();
#endif
    result = d_local_prompt_decoder_stop();
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
    uint32_t done_ms = timer_get_ms();
    if (s_prompt.active_source == D_LOCAL_PROMPT_WAKEUP) {
        LOGI("PROMPT", "T7 %s ticket=%u gen=%u t_ms=%u stop_cost_ms=%u rc=%d",
             result == D_OK ? "released" : "retained", (unsigned)s_wakeup.ticket,
             (unsigned)s_prompt.state.generation, (unsigned)done_ms, (unsigned)(done_ms - stop_ms), result);
    }
#endif
    spin_lock(&s_prompt_lock);
    /* 清理成功只证明已静音，不证明播放过程成功。 */
    if (s_prompt.active_source == D_LOCAL_PROMPT_POMODORO) {
        if (result != D_OK) s_prompt.state.error = result;
        else if (d_local_prompt_decoder_result() != D_OK) s_prompt.state.error = d_local_prompt_decoder_result();
    } else if (s_prompt.active_source == D_LOCAL_PROMPT_DAC_WARMUP) {
        if (result != D_OK && s_prompt.state.pending) s_prompt.state.error = result;
    } else if ((s_prompt.active_source == D_LOCAL_PROMPT_PREVIEW ||
                s_prompt.active_source == D_LOCAL_PROMPT_ALARM) &&
               (result != D_OK || d_local_prompt_decoder_result() != D_OK)) {
        s_alert_owner.error = result != D_OK ? result : d_local_prompt_decoder_result();
        if (d_local_prompt_alert_request_current_locked(s_prompt.active_source))
            s_sources[s_prompt.active_source].error = s_alert_owner.error;
    }
    s_prompt.stop_failed = result != D_OK;
    s_prompt.wake_stop_retry = 0U;
    s_prompt.wake_stop_reported = 0U;
    if (result == D_OK) {
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
        if (s_prompt.active_source == D_LOCAL_PROMPT_WAKEUP) s_wakeup.released_ms = done_ms;
#endif
        s_prompt.decoder_owned = 0U;
        s_prompt.decoder_started = 0U;
        s_prompt.stop_requested = 0U;
        s_prompt.playing_event = 0U;
        if (s_prompt.active_source == D_LOCAL_PROMPT_PREVIEW &&
            s_sources[D_LOCAL_PROMPT_PREVIEW].request.generation == s_alert_owner.request.generation)
            s_sources[D_LOCAL_PROMPT_PREVIEW].wanted = 0U;
    }
    spin_unlock(&s_prompt_lock);
}

/**
 * @brief 在提示音任务中消费媒体或闹铃音量请求并发布完成编号。
 * @note 解码调用在锁外；超时请求不能因迟到成功变成成功结果。
 */
static void d_local_prompt_process_volume(void)
{
    uint32_t request;
    uint8_t volume;
    uint8_t alert;
    uint8_t apply_decoder;
    d_err_t result;
    spin_lock(&s_prompt_lock);
    request = s_prompt.volume_request;
    volume = s_prompt.target_volume;
    alert = s_prompt.volume_is_alert;
    apply_decoder = s_prompt.decoder_owned &&
        (alert ? (s_prompt.active_source == D_LOCAL_PROMPT_ALARM || s_prompt.active_source == D_LOCAL_PROMPT_PREVIEW) :
                 (s_prompt.active_source == D_LOCAL_PROMPT_POMODORO || s_prompt.active_source == D_LOCAL_PROMPT_WAKEUP));
    if (request == s_prompt.volume_completed) { spin_unlock(&s_prompt_lock); return; }
    spin_unlock(&s_prompt_lock);
    result = apply_decoder ? d_local_prompt_decoder_volume(volume) : D_OK;
    spin_lock(&s_prompt_lock);
    if (s_prompt.volume_expired) result = D_ERR_TIMEOUT;
    if (result == D_OK) {
        if (alert) s_prompt.alert_volume = volume;
        else s_prompt.volume = volume;
    } else {
        if (apply_decoder) s_prompt.stop_requested = 1U;
        if (alert) s_alert_owner.error = result;
        else s_prompt.state.error = result;
    }
    s_prompt.volume_error = result;
    if (!alert) s_prompt.media_volume_error = result;
    s_prompt.volume_completed = request;
    spin_unlock(&s_prompt_lock);
}

/**
 * @brief 满足优先级、前台、期限与音量条件时启动番茄钟提示音。
 * @note 先声明解码所有权，再在锁外 OPEN/START；失败也经 STOP 收尾。
 */
static void d_local_prompt_process_start(void)
{
    uint32_t generation;
    uint8_t volume;
    uint8_t busy = d_local_prompt_foreground_busy();
    d_err_t result;
    spin_lock(&s_prompt_lock);
    if (s_prompt.state.pending &&
        (uint32_t)((uint32_t)timer_get_ms() - s_prompt.created_ms) >= D_LOCAL_PROMPT_WAIT_MS)
        s_prompt.state.pending = 0U;
    if (!s_prompt.state.pending || s_prompt.decoder_owned || s_prompt.state.foreground ||
        s_prompt.state.quiescing || busy || s_prompt.media_volume_error != D_OK ||
        s_prompt.volume_request != s_prompt.volume_completed || s_alert_owner.token ||
        s_sources[D_LOCAL_PROMPT_ALARM].wanted || s_sources[D_LOCAL_PROMPT_PREVIEW].wanted) {
        spin_unlock(&s_prompt_lock); return;
    }
    volume = s_prompt.volume;
    s_prompt.state.pending = 0U;
    if (volume == 0U) { spin_unlock(&s_prompt_lock); return; }
    s_prompt.state.generation++;
    if (s_prompt.state.generation == 0U) s_prompt.state.generation = 1U;
    generation = s_prompt.state.generation;
    s_prompt.decoder_owned = 1U; /* OPEN/START 在途也属于已占用资源。 */
    s_prompt.decoder_started = 0U;
    s_prompt.playing_event = s_prompt.state.event_id;
    s_prompt.active_source = D_LOCAL_PROMPT_POMODORO;
    s_prompt.stop_requested = 0U;
    s_prompt.stop_failed = 0U;
    spin_unlock(&s_prompt_lock);
    result = d_local_prompt_decoder_start_checked(generation, volume, D_PROMPT_PCM_ONCE,
                                                   d_local_prompt_start_permitted);
    d_local_prompt_start_completed(generation, result);
    d_local_prompt_process_stop();
}

/**
 * @brief 只向匹配所有者及当前来源请求发布交接错误。
 * @param[in] token 闹铃所有者占用票据。
 * @param[in] result 交接或解码错误。
 */
static void d_local_prompt_alert_error(uint32_t token, d_err_t result)
{
    spin_lock(&s_prompt_lock);
    if (s_alert_owner.token == token) {
        s_alert_owner.error = result;
        if (d_local_prompt_alert_request_current_locked(s_alert_owner.request.source)) {
            s_sources[s_alert_owner.request.source].error = result;
            s_sources[s_alert_owner.request.source].pending = 0U;
        }
    }
    spin_unlock(&s_prompt_lock);
}

/**
 * @brief 确认解码已停止后释放音量，再回调归还语音交接所有权。
 * @note 音量仍 held 或 busy 时继续保留所有者；释放回调在锁外执行。
 */
static void d_local_prompt_alert_release(void)
{
    d_device_volume_alert_snapshot_t volume;
    const d_local_prompt_handoff_t *handoff;
    uint32_t token, next_token;
    uint8_t volume_sent, release_sent, handoff_sent;
    d_err_t result;
    spin_lock(&s_prompt_lock);
    token = s_alert_owner.token;
    if (!token || s_prompt.decoder_owned) { spin_unlock(&s_prompt_lock); return; }
    volume_sent = s_alert_owner.volume_sent;
    release_sent = s_alert_owner.release_sent;
    handoff_sent = s_alert_owner.handoff_sent;
    handoff = s_alarm_handoff;
    spin_unlock(&s_prompt_lock);
    if (volume_sent) {
        if (!release_sent) {
            result = d_device_volume_alert_end(token);
            if (result != D_OK) { d_local_prompt_alert_error(token, result); return; }
            spin_lock(&s_prompt_lock);
            if (s_alert_owner.token == token) s_alert_owner.release_sent = 1U;
            spin_unlock(&s_prompt_lock);
        }
        d_device_volume_get_alert_snapshot(&volume);
        if (volume.held || volume.busy) {
            if (volume.error != D_OK) d_local_prompt_alert_error(token, volume.error);
            return;
        }
    }
    spin_lock(&s_prompt_lock);
    next_token = s_alert_owner.next_token;
    /* 物理播放与音量占用均已停止；语音释放回调返回前继续保留
     * 可观察所有者，同时允许该回调恢复待机。 */
    s_alert_owner.releasing = 1U;
    spin_unlock(&s_prompt_lock);
    if (handoff_sent && handoff != NULL) handoff->release(token);
    spin_lock(&s_prompt_lock);
    memset(&s_alert_owner, 0, sizeof(s_alert_owner));
    s_alert_owner.next_token = next_token;
    spin_unlock(&s_prompt_lock);
}

/**
 * @brief 优先选择闹铃，其次试听，并分配非零所有者占用票据。
 * @return 已有或新选中所有者返回 1；当前不能选择返回 0。
 * @note 调用者持有 s_prompt_lock；现有解码器未停止时仅提交停止意图。
 */
static uint8_t d_local_prompt_alert_select_locked(void)
{
    d_local_prompt_source_e source;
    d_local_prompt_slot_t *slot;
    if (s_alert_owner.token) return 1U;
    source = s_sources[D_LOCAL_PROMPT_ALARM].wanted ? D_LOCAL_PROMPT_ALARM : D_LOCAL_PROMPT_PREVIEW;
    slot = &s_sources[source];
    if (!slot->wanted || !slot->pending || slot->error != D_OK || s_prompt.state.quiescing) return 0U;
    if (s_prompt.decoder_owned) {
        s_prompt.stop_requested = 1U;
        if (s_prompt.stop_failed) slot->error = D_ERR_IO;
        return 0U;
    }
    if (++s_alert_owner.next_token == 0U) ++s_alert_owner.next_token;
    s_alert_owner.token = s_alert_owner.next_token;
    s_alert_owner.request = slot->request;
    return 1U;
}

/**
 * @brief 推进闹铃或试听的交接、音量确认、启动和释放状态。
 * @note 交接与解码调用在锁外；受理与完成确认分离，错误或过期不会宣称资源释放。
 */
static void d_local_prompt_process_alert(void)
{
    d_local_prompt_request_t request;
    d_device_volume_alert_snapshot_t volume;
    const d_local_prompt_handoff_t *handoff;
    uint32_t token, generation;
    uint8_t release, handoff_sent, volume_sent, started;
    uint8_t ready = 0U;
    d_err_t error, result;
    spin_lock(&s_prompt_lock);
    if (s_sources[D_LOCAL_PROMPT_ALARM].wanted && s_sources[D_LOCAL_PROMPT_ALARM].pending &&
        (uint32_t)((uint32_t)timer_get_ms() - s_sources[D_LOCAL_PROMPT_ALARM].request.created_ms) >= D_LOCAL_PROMPT_HANDOFF_MS) {
        s_sources[D_LOCAL_PROMPT_ALARM].error = D_ERR_TIMEOUT;
        s_sources[D_LOCAL_PROMPT_ALARM].pending = 0U;
        if (s_alert_owner.token && s_alert_owner.request.source == D_LOCAL_PROMPT_ALARM)
            s_alert_owner.error = D_ERR_TIMEOUT;
    }
    if (!d_local_prompt_alert_select_locked()) { spin_unlock(&s_prompt_lock); return; }
    token = s_alert_owner.token; request = s_alert_owner.request;
    release = s_prompt.state.quiescing || !s_sources[request.source].wanted ||
        request.event_id != s_sources[request.source].request.event_id ||
        request.generation != s_sources[request.source].request.generation ||
        (request.source == D_LOCAL_PROMPT_PREVIEW && s_sources[D_LOCAL_PROMPT_ALARM].wanted);
    if (release && s_prompt.decoder_owned) s_prompt.stop_requested = 1U;
    handoff_sent = s_alert_owner.handoff_sent; volume_sent = s_alert_owner.volume_sent;
    started = s_alert_owner.start_issued; error = s_alert_owner.error; handoff = s_alarm_handoff;
    spin_unlock(&s_prompt_lock);
    if (release) { d_local_prompt_alert_release(); return; }
    if (error != D_OK || started) return;
    if ((uint32_t)((uint32_t)timer_get_ms() - request.created_ms) >=
        (request.source == D_LOCAL_PROMPT_ALARM ? D_LOCAL_PROMPT_HANDOFF_MS : 2000U)) {
        d_local_prompt_alert_error(token, D_ERR_TIMEOUT);
        if (request.source == D_LOCAL_PROMPT_PREVIEW) d_local_prompt_cancel_source(request.source, request.generation);
        return;
    }
#if D_FEATURE_QWEN || D_PRODUCT_MUSIC_ENABLE
    if (request.source == D_LOCAL_PROMPT_ALARM) {
        if (handoff == NULL) return;
        if (!handoff_sent) {
            result = handoff->begin(token);
            if (result == D_ERR_NOT_READY) return;
            if (result != D_OK) { d_local_prompt_alert_error(token, result); return; }
            spin_lock(&s_prompt_lock); s_alert_owner.handoff_sent = 1U; spin_unlock(&s_prompt_lock);
        }
        result = handoff->poll(token, &ready);
        if (result != D_OK) { d_local_prompt_alert_error(token, result); return; }
        if (!ready) return;
    }
#else
    (void)handoff; (void)handoff_sent; (void)ready;
#endif
    if (!volume_sent) {
        result = d_device_volume_alert_begin(token, request.volume);
        if (result == D_ERR_NOT_READY) return;
        if (result != D_OK) { d_local_prompt_alert_error(token, result); return; }
        spin_lock(&s_prompt_lock); s_alert_owner.volume_sent = 1U; spin_unlock(&s_prompt_lock);
    }
    d_device_volume_get_alert_snapshot(&volume);
    if (volume.error != D_OK) { d_local_prompt_alert_error(token, volume.error); return; }
    if (volume.token != token || !volume.requested || volume.busy || volume.revision != volume.completed_revision) return;
    spin_lock(&s_prompt_lock);
    if (s_prompt.state.quiescing || !s_sources[request.source].wanted ||
        s_sources[request.source].request.generation != request.generation) { spin_unlock(&s_prompt_lock); return; }
    s_sources[request.source].pending = 0U;
    s_prompt.decoder_owned = 1U;
    s_prompt.decoder_started = 0U;
    s_prompt.active_source = (uint8_t)request.source;
    s_prompt.playing_event = 0U;
    if (++s_prompt.state.generation == 0U) ++s_prompt.state.generation;
    generation = s_prompt.state.generation;
    s_prompt.stop_requested = s_prompt.stop_failed = 0U;
    s_alert_owner.start_issued = 1U;
    spin_unlock(&s_prompt_lock);
    result = d_local_prompt_decoder_start_checked(generation, request.volume,
        request.source == D_LOCAL_PROMPT_ALARM ? D_PROMPT_PCM_REPEAT : D_PROMPT_PCM_ONCE,
        d_local_prompt_start_permitted);
    d_local_prompt_start_completed(generation, result);
    d_local_prompt_process_stop();
}

/**
 * @brief 检查预热请求与全部本地空闲条件，供读 VM 前和占用前复核。
 * @return 请求仍有效且没有更高优先级工作时返回非零。
 * @note 调用者持有 s_prompt_lock，外部前台探针另在锁外调用。
 */
static uint8_t d_local_prompt_can_warmup_locked(void)
{
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
    if (s_wakeup.pending) return 0U;
#endif
    return s_prompt.dac_warmup_requested && !s_prompt.dac_warmup_attempted &&
           s_prompt.state.ready && !s_prompt.state.quiescing &&
           !s_prompt.decoder_owned && !s_prompt.stop_failed &&
           !s_prompt.state.foreground && !s_prompt.state.pending && !s_alert_owner.token &&
           !s_sources[D_LOCAL_PROMPT_ALARM].wanted && !s_sources[D_LOCAL_PROMPT_PREVIEW].wanted &&
           s_prompt.volume_request == s_prompt.volume_completed;
}

/**
 * @brief 空闲时仅为确实缺失校准记录的 DAC 执行一次静音 OPEN 和受检停止。
 * @note 仅提示音任务调用。查 VM、解码和日志均在锁外，STOP 失败保留占用且不读回。
 */
static void d_local_prompt_process_dac_warmup(void)
{
    d_local_prompt_dac_trim_state_e trim_state;
    d_local_prompt_dac_trim_state_e after_state;
    uint32_t generation;
    uint8_t idle;
    uint8_t owned_after;
    d_err_t prepare_rc;

    spin_lock(&s_prompt_lock);
    idle = d_local_prompt_can_warmup_locked();
    spin_unlock(&s_prompt_lock);
    if (!idle || d_local_prompt_foreground_busy()) return;

    trim_state = d_local_prompt_decoder_dac_trim_state();
    uint8_t busy = d_local_prompt_foreground_busy();
    spin_lock(&s_prompt_lock);
    if (!s_prompt.dac_warmup_requested || s_prompt.state.quiescing) {
        spin_unlock(&s_prompt_lock);
        return;
    }
    if (trim_state == D_LOCAL_PROMPT_DAC_TRIM_ABSENT && (busy || !d_local_prompt_can_warmup_locked())) {
        spin_unlock(&s_prompt_lock);
        return;
    }
    s_prompt.dac_warmup_requested = 0U;
    s_prompt.dac_warmup_attempted = 1U;
    if (trim_state != D_LOCAL_PROMPT_DAC_TRIM_ABSENT) {
        spin_unlock(&s_prompt_lock);
        if (trim_state != D_LOCAL_PROMPT_DAC_TRIM_PRESENT)
            LOGW("PROMPT", "DAC trim warmup skipped: state=%d", (int)trim_state);
        return;
    }
    if (++s_prompt.state.generation == 0U) ++s_prompt.state.generation;
    generation = s_prompt.state.generation;
    s_prompt.active_source = D_LOCAL_PROMPT_DAC_WARMUP;
    s_prompt.decoder_owned = 1U;
    s_prompt.decoder_started = 0U;
    s_prompt.stop_requested = 0U;
    s_prompt.stop_failed = 0U;
    s_prompt.started_ms = (uint32_t)timer_get_ms();
    spin_unlock(&s_prompt_lock);

    prepare_rc = d_local_prompt_decoder_prepare_dac(generation);
    spin_lock(&s_prompt_lock);
    s_prompt.stop_requested = 1U;
    spin_unlock(&s_prompt_lock);
    d_local_prompt_process_stop();

    spin_lock(&s_prompt_lock);
    owned_after = s_prompt.decoder_owned;
    spin_unlock(&s_prompt_lock);
    if (owned_after) {
        LOGW("PROMPT", "DAC trim warmup degraded: STOP failed, prepare=%d", (int)prepare_rc);
        return;
    }
    after_state = d_local_prompt_decoder_dac_trim_state();
    if (prepare_rc == D_OK && after_state == D_LOCAL_PROMPT_DAC_TRIM_PRESENT) {
        LOGI("PROMPT", "DAC trim warmup confirmed");
    } else {
        LOGW("PROMPT", "DAC trim warmup degraded: prepare=%d state=%d", (int)prepare_rc, (int)after_state);
    }
}

/**
 * @brief 在同一队列上下文处理解码事件、停止、音量及来源调度，最后检查预热。
 * @param[in] context 任务兼容参数，本实现不使用。
 */
static void d_local_prompt_worker(void *context)
{
    int messages[16];
    (void)context;
    for (;;) {
        /* SDK 在该队列接收内部派发服务回调。 */
        (void)__os_taskq_pend(messages, 16, 2);
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
        d_local_prompt_process_wakeup();
#endif
        d_local_prompt_process_stop();
        d_local_prompt_process_volume();
        d_local_prompt_process_alert();
        d_local_prompt_process_start();
        d_local_prompt_process_dac_warmup();
    }
}

#if !D_FEATURE_QWEN && !D_PRODUCT_MUSIC_ENABLE
/**
 * @brief 将设备媒体音量回调转交提示音任务处理。
 * @param[in] percent 设备目标音量。
 * @param[in] context 后端兼容参数，本实现不使用。
 * @return 提示音音量请求的实际完成结果。
 */
static d_err_t d_local_prompt_volume_backend(uint8_t percent, void *context)
{
    (void)context;
    return d_local_prompt_apply_volume(percent, D_DEVICE_VOLUME_TIMEOUT_MS);
}
static const d_device_volume_backend_t s_prompt_volume_backend = {d_local_prompt_volume_backend, NULL};
#endif

/**
 * @brief 将闹铃音量回调转交提示音任务处理。
 * @param[in] percent 闹铃目标音量。
 * @param[in] context 后端兼容参数，本实现不使用。
 * @return 闹铃音量请求的实际完成结果。
 */
static d_err_t d_local_prompt_alert_volume_backend(uint8_t percent, void *context)
{
    (void)context;
    return d_local_prompt_apply_volume_kind(percent, D_DEVICE_VOLUME_TIMEOUT_MS, 1U);
}
static const d_device_volume_backend_t s_alert_volume_backend = {d_local_prompt_alert_volume_backend, NULL};

/**
 * @brief 一次性创建持久提示音任务并注册所需音量后端。；完整合同见 d_local_prompt.h。
 */
d_err_t d_local_prompt_init(void)
{
    d_err_t result;
    spin_lock(&s_prompt_lock);
    if (s_prompt.attempted) {
        result = s_prompt.state.ready ? D_OK : D_ERR_NOT_READY;
        spin_unlock(&s_prompt_lock); return result;
    }
    s_prompt.attempted = 1U;
    spin_unlock(&s_prompt_lock);
    s_prompt.volume = d_device_volume_get();
    s_prompt.target_volume = s_prompt.volume;
    result = thread_fork("local_prompt", 12, 1024, 128, &s_prompt.task_pid,
                         d_local_prompt_worker, NULL) == OS_NO_ERR ? D_OK : D_ERR_IO;
    spin_lock(&s_prompt_lock);
    s_prompt.state.ready = result == D_OK;
    s_prompt.state.error = result;
    spin_unlock(&s_prompt_lock);
    if (result == D_OK) {
        d_err_t alert_result = d_device_volume_register_alert_backend(&s_alert_volume_backend);
        spin_lock(&s_prompt_lock);
        s_prompt.alert_backend_ready = alert_result == D_OK;
        spin_unlock(&s_prompt_lock);
    }
#if !D_FEATURE_QWEN && !D_PRODUCT_MUSIC_ENABLE
    if (result == D_OK) {
        result = d_device_volume_register_backend(&s_prompt_volume_backend);
        spin_lock(&s_prompt_lock);
        s_prompt.state.error = result;
        s_prompt.state.ready = result == D_OK;
        spin_unlock(&s_prompt_lock);
    }
#endif
    return result;
}

/** @brief 合并重复的预热请求，解锁后唤醒提示音任务。 */
d_err_t d_local_prompt_warmup_dac(void)
{
    spin_lock(&s_prompt_lock);
    if (!s_prompt.state.ready || s_prompt.state.quiescing) {
        spin_unlock(&s_prompt_lock);
        return D_ERR_NOT_READY;
    }
    if (s_prompt.dac_warmup_attempted || s_prompt.dac_warmup_requested) {
        spin_unlock(&s_prompt_lock);
        return D_OK;
    }
    s_prompt.dac_warmup_requested = 1U;
    spin_unlock(&s_prompt_lock);
    d_local_prompt_wake();
    return D_OK;
}

/**
 * @brief 复制番茄钟提示音的当前状态。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_get_snapshot(d_local_prompt_snapshot_t *snapshot)
{
    if (snapshot == NULL) return;
    spin_lock(&s_prompt_lock);
    *snapshot = s_prompt.state;
    snapshot->playing = s_prompt.decoder_owned && s_prompt.decoder_started && s_prompt.active_source == D_LOCAL_PROMPT_POMODORO;
    spin_unlock(&s_prompt_lock);
}

/**
 * @brief 受理未取消且不旧于当前事件的番茄钟提示音。
 * @param[in] event_id 非零事件编号。
 * @param[in] created_ms 设备单调时钟上的创建时刻。
 * @return 受理返回 D_OK；无效编号、未就绪或旧事件返回对应错误。
 * @note 最新事件覆盖待播事件；已播放旧事件通过停止意图收尾。
 */
static d_err_t d_local_prompt_request_pomodoro(uint32_t event_id, uint32_t created_ms)
{
    spin_lock(&s_prompt_lock);
    if (!event_id) { spin_unlock(&s_prompt_lock); return D_ERR_INVALID_ARG; }
    if (!s_prompt.state.ready || s_prompt.state.quiescing) { spin_unlock(&s_prompt_lock); return D_ERR_NOT_READY; }
    if (!d_local_prompt_after(event_id, s_prompt.canceled_event) ||
        (event_id != s_prompt.state.event_id && !d_local_prompt_after(event_id, s_prompt.state.event_id))) {
        spin_unlock(&s_prompt_lock); return D_ERR_BUSY;
    }
    if (event_id != s_prompt.state.event_id) {
        s_prompt.state.event_id = event_id;
        s_prompt.created_ms = created_ms;
        s_prompt.state.pending = 1U;
        if (s_prompt.active_source == D_LOCAL_PROMPT_POMODORO ||
            s_prompt.active_source == D_LOCAL_PROMPT_DAC_WARMUP) {
            /* 仅新事件授权一次 STOP 重试，失败时仍由原所有者占用解码器。 */
            s_prompt.stop_requested = s_prompt.decoder_owned;
            s_prompt.stop_failed = 0U;
        }
    }
    spin_unlock(&s_prompt_lock);
    d_local_prompt_wake();
    return D_OK;
}

/**
 * @brief 按最新事件优先策略提交番茄钟提示音。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_request(uint32_t event_id, uint32_t created_ms)
{ (void)d_local_prompt_request_pomodoro(event_id, created_ms); }

/**
 * @brief 取消不新于指定事件的番茄钟提示音。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_cancel(uint32_t event_id)
{
    spin_lock(&s_prompt_lock);
    if (event_id == 0U) event_id = s_prompt.state.event_id;
    if (d_local_prompt_after(event_id, s_prompt.canceled_event)) s_prompt.canceled_event = event_id;
    if (!d_local_prompt_after(s_prompt.state.event_id, event_id)) s_prompt.state.pending = 0U;
    if (s_prompt.active_source == D_LOCAL_PROMPT_POMODORO && !d_local_prompt_after(s_prompt.playing_event, event_id)) {
        s_prompt.stop_requested = 1U;
        s_prompt.stop_failed = 0U;
    }
    spin_unlock(&s_prompt_lock);
    d_local_prompt_wake();
}

/**
 * @brief 使用兼容所有者位 1 请求前台占用。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_foreground_begin(void)
{
    d_local_prompt_foreground_set(1U, 1U);
}

/**
 * @brief 独立设置或清除指定所有者的前台占用位。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_foreground_set(uint32_t owner_bit, uint8_t held)
{
    spin_lock(&s_prompt_lock);
    if (held) s_foreground_holds |= owner_bit;
    else s_foreground_holds &= ~owner_bit;
    s_prompt.state.foreground = s_foreground_holds != 0U;
    if (held) s_sources[D_LOCAL_PROMPT_PREVIEW].wanted = s_sources[D_LOCAL_PROMPT_PREVIEW].pending = 0U;
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
    if (s_foreground_holds != 1U) d_local_prompt_wakeup_revoke_locked();
#endif
    if (held && s_prompt.active_source != D_LOCAL_PROMPT_ALARM &&
        s_prompt.active_source != D_LOCAL_PROMPT_WAKEUP &&
        s_prompt.active_source != D_LOCAL_PROMPT_DAC_WARMUP) {
        s_prompt.stop_requested = 1U;
        s_prompt.stop_failed = 0U;
    }
    spin_unlock(&s_prompt_lock);
    d_local_prompt_wake();
}

/**
 * @brief 释放兼容所有者位 1 的前台占用。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_foreground_end(void)
{
    d_local_prompt_foreground_set(1U, 0U);
}

/**
 * @brief 在后台限时等待解码与闹铃所有权释放。；完整合同见 d_local_prompt.h。
 */
d_err_t d_local_prompt_wait_stopped(uint32_t timeout_ms)
{
    uint32_t started = (uint32_t)timer_get_ms();
    for (;;) {
        uint8_t playing;
        uint8_t failed;
        uint8_t alarm;
        spin_lock(&s_prompt_lock);
        playing = s_prompt.decoder_owned || s_alert_owner.token != 0U;
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
        playing |= s_wakeup.pending;
#endif
        failed = s_prompt.stop_failed || (s_alert_owner.token && s_alert_owner.error != D_OK);
        alarm = !s_prompt.state.quiescing && s_sources[D_LOCAL_PROMPT_ALARM].wanted;
        spin_unlock(&s_prompt_lock);
        if (alarm) return D_ERR_BUSY;
        if (!playing) return D_OK;
        if (failed) return D_ERR_IO;
        if ((uint32_t)((uint32_t)timer_get_ms() - started) >= timeout_ms) return D_ERR_TIMEOUT;
        os_time_dly(1);
    }
}

/**
 * @brief 串行提交指定类别音量，并有界等待提示音任务的完成编号。
 * @param[in] percent 0～100 的目标音量。
 * @param[in] timeout_ms 最多等待毫秒数。
 * @param[in] alert 非零更新闹铃音量，0 更新媒体音量。
 * @return 实际音量执行结果；参数、就绪、忙或期限错误返回对应值。
 * @note 超时保留未完成请求，标记过期并请求停止，不能提前复用该槽。
 */
static d_err_t d_local_prompt_apply_volume_kind(uint8_t percent, uint32_t timeout_ms, uint8_t alert)
{
    uint32_t request;
    uint32_t started = (uint32_t)timer_get_ms();
    if (percent > 100U) return D_ERR_INVALID_ARG;
    spin_lock(&s_prompt_lock);
    if (!s_prompt.state.ready) { spin_unlock(&s_prompt_lock); return D_ERR_NOT_READY; }
    if (s_prompt.volume_request != s_prompt.volume_completed) { spin_unlock(&s_prompt_lock); return D_ERR_BUSY; }
    s_prompt.target_volume = percent;
    s_prompt.volume_is_alert = alert;
    s_prompt.volume_expired = 0U;
    s_prompt.volume_request++;
    request = s_prompt.volume_request;
    spin_unlock(&s_prompt_lock);
    d_local_prompt_wake();
    for (;;) {
        uint8_t complete;
        d_err_t result;
        spin_lock(&s_prompt_lock);
        complete = s_prompt.volume_completed == request;
        result = s_prompt.volume_error;
        spin_unlock(&s_prompt_lock);
        if (complete) return result;
        if ((uint32_t)((uint32_t)timer_get_ms() - started) >= timeout_ms) {
            spin_lock(&s_prompt_lock);
            if (s_prompt.volume_completed == request) {
                result = s_prompt.volume_error;
            } else {
                s_prompt.volume_expired = 1U;
                s_prompt.volume_error = D_ERR_TIMEOUT;
                if (alert) s_alert_owner.error = D_ERR_TIMEOUT;
                else { s_prompt.state.error = D_ERR_TIMEOUT; s_prompt.media_volume_error = D_ERR_TIMEOUT; }
                s_prompt.stop_requested = 1U;
                result = D_ERR_TIMEOUT;
            }
            spin_unlock(&s_prompt_lock);
            d_local_prompt_wake();
            return result;
        }
        os_time_dly(1);
    }
}

/**
 * @brief 向提示音任务提交媒体音量并限时等待完成确认。；完整合同见 d_local_prompt.h。
 */
d_err_t d_local_prompt_apply_volume(uint8_t percent, uint32_t timeout_ms)
{ return d_local_prompt_apply_volume_kind(percent, timeout_ms, 0U); }

/**
 * @brief 禁止新播放，取消全部待执行来源并请求停止。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_quiesce_begin(void)
{
    spin_lock(&s_prompt_lock);
    s_prompt.state.quiescing = 1U;
    s_prompt.dac_warmup_requested = 0U;
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
    d_local_prompt_wakeup_revoke_locked();
#endif
    s_prompt.state.pending = 0U;
    s_sources[D_LOCAL_PROMPT_ALARM].wanted = s_sources[D_LOCAL_PROMPT_ALARM].pending = 0U;
    s_sources[D_LOCAL_PROMPT_PREVIEW].wanted = s_sources[D_LOCAL_PROMPT_PREVIEW].pending = 0U;
    s_alert_owner.release_sent = 0U;
    s_prompt.stop_requested = 1U;
    if (s_prompt.active_source != D_LOCAL_PROMPT_WAKEUP) s_prompt.stop_failed = 0U;
    spin_unlock(&s_prompt_lock);
    d_local_prompt_wake();
}

/**
 * @brief 解除静默准入限制，不恢复已经取消的请求。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_quiesce_cancel(void)
{
    spin_lock(&s_prompt_lock);
    s_prompt.state.quiescing = 0U;
    spin_unlock(&s_prompt_lock);
}

/**
 * @brief 注册闹铃抢占语音与媒体的交接回调。；完整合同见 d_local_prompt.h。
 */
d_err_t d_local_prompt_register_alarm_handoff(const d_local_prompt_handoff_t *handoff)
{
    if (handoff == NULL || handoff->begin == NULL || handoff->poll == NULL || handoff->release == NULL)
        return D_ERR_INVALID_ARG;
    spin_lock(&s_prompt_lock);
    if (s_alarm_handoff != NULL && s_alarm_handoff != handoff) { spin_unlock(&s_prompt_lock); return D_ERR_BUSY; }
    s_alarm_handoff = handoff;
    spin_unlock(&s_prompt_lock);
    d_local_prompt_wake();
    return D_OK;
}

/**
 * @brief 检查是否存在闹铃请求或尚未进入释放阶段的闹铃所有者。；完整合同见 d_local_prompt.h。
 */
uint8_t d_local_prompt_alarm_requested(void)
{
    uint8_t requested;
    spin_lock(&s_prompt_lock);
    requested = s_sources[D_LOCAL_PROMPT_ALARM].wanted ||
        (s_alert_owner.token && !s_alert_owner.releasing && s_alert_owner.request.source == D_LOCAL_PROMPT_ALARM);
    spin_unlock(&s_prompt_lock);
    return requested;
}

/**
 * @brief 按来源和代次受理提示音、试听或闹铃意图。；完整合同见 d_local_prompt.h。
 */
d_err_t d_local_prompt_request_source(const d_local_prompt_request_t *request)
{
    d_local_prompt_slot_t *slot;
    d_device_volume_alert_snapshot_t volume;
    if (request == NULL || request->source < D_LOCAL_PROMPT_POMODORO || request->source > D_LOCAL_PROMPT_ALARM ||
        !request->event_id || !request->generation) return D_ERR_INVALID_ARG;
    if (request->source == D_LOCAL_PROMPT_POMODORO) {
        if (request->generation != request->event_id) return D_ERR_INVALID_ARG;
        return d_local_prompt_request_pomodoro(request->event_id, request->created_ms);
    }
    if (request->volume < 1U || request->volume > 100U) return D_ERR_INVALID_ARG;
    if (request->source == D_LOCAL_PROMPT_PREVIEW && d_local_prompt_foreground_busy()) return D_ERR_BUSY;
    d_device_volume_get_alert_snapshot(&volume);
    if (!volume.ready) return D_ERR_NOT_READY;
    spin_lock(&s_prompt_lock);
    slot = &s_sources[request->source];
    if (!s_prompt.state.ready || !s_prompt.alert_backend_ready || s_prompt.state.quiescing) {
        spin_unlock(&s_prompt_lock); return D_ERR_NOT_READY;
    }
    if (request->source == D_LOCAL_PROMPT_PREVIEW && (s_prompt.state.foreground || s_sources[D_LOCAL_PROMPT_ALARM].wanted ||
        (s_alert_owner.token && s_alert_owner.request.source == D_LOCAL_PROMPT_ALARM))) {
        spin_unlock(&s_prompt_lock); return D_ERR_BUSY;
    }
    if (!d_local_prompt_after(request->generation, slot->canceled_generation) ||
        (slot->request.generation && request->generation != slot->request.generation &&
         !d_local_prompt_after(request->generation, slot->request.generation))) {
        spin_unlock(&s_prompt_lock); return D_ERR_BUSY;
    }
    if (request->generation == slot->request.generation) {
        d_err_t result = request->event_id == slot->request.event_id ? D_OK : D_ERR_INVALID_ARG;
        spin_unlock(&s_prompt_lock); return result;
    }
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
    if (request->source == D_LOCAL_PROMPT_ALARM) d_local_prompt_wakeup_revoke_locked();
#endif
    slot->request = *request;
    slot->wanted = slot->pending = 1U;
    slot->error = D_OK;
    if (s_prompt.decoder_owned) s_prompt.stop_requested = 1U;
    if (s_prompt.active_source != D_LOCAL_PROMPT_WAKEUP) s_prompt.stop_failed = 0U;
    s_alert_owner.release_sent = 0U;
    spin_unlock(&s_prompt_lock);
    d_local_prompt_wake();
    return D_OK;
}

/**
 * @brief 取消某来源中不新于指定代次的请求。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_cancel_source(d_local_prompt_source_e source, uint32_t through_generation)
{
    d_local_prompt_slot_t *slot;
    if (source < D_LOCAL_PROMPT_POMODORO || source >= D_LOCAL_PROMPT_SOURCE_COUNT) return;
    if (source == D_LOCAL_PROMPT_WAKEUP) {
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
        spin_lock(&s_prompt_lock);
        if (!through_generation || !d_local_prompt_after(s_wakeup.ticket, through_generation))
            d_local_prompt_wakeup_revoke_locked();
        spin_unlock(&s_prompt_lock);
        d_local_prompt_wake();
#endif
        return;
    }
    if (source == D_LOCAL_PROMPT_POMODORO) { d_local_prompt_cancel(through_generation); return; }
    spin_lock(&s_prompt_lock);
    slot = &s_sources[source];
    if (!through_generation) through_generation = slot->request.generation;
    if (d_local_prompt_after(through_generation, slot->canceled_generation)) slot->canceled_generation = through_generation;
    if (!d_local_prompt_after(slot->request.generation, through_generation)) slot->wanted = slot->pending = 0U;
    if (s_alert_owner.token && s_alert_owner.request.source == source &&
        !d_local_prompt_after(s_alert_owner.request.generation, through_generation)) {
        s_prompt.stop_requested = 1U;
        s_prompt.stop_failed = 0U;
        s_alert_owner.release_sent = 0U;
        s_alert_owner.error = D_OK;
    }
    spin_unlock(&s_prompt_lock);
    d_local_prompt_wake();
}

/**
 * @brief 读取来源的请求、播放与资源占用状态。；完整合同见 d_local_prompt.h。
 */
void d_local_prompt_get_source_snapshot(d_local_prompt_source_e source, d_local_prompt_source_snapshot_t *snapshot)
{
    d_device_volume_alert_snapshot_t volume;
    uint32_t now = (uint32_t)timer_get_ms();
    if (snapshot == NULL) return;
    memset(snapshot, 0, sizeof(*snapshot));
    if (source < D_LOCAL_PROMPT_POMODORO || source >= D_LOCAL_PROMPT_SOURCE_COUNT) return;
    d_device_volume_get_alert_snapshot(&volume);
    spin_lock(&s_prompt_lock);
    snapshot->ready = s_prompt.state.ready;
    if (source == D_LOCAL_PROMPT_WAKEUP) {
#if D_QWEN_WAKEUP_LOCAL_CUE_ENABLE
        snapshot->event_id = snapshot->generation = s_wakeup.ticket;
        snapshot->released_ms = s_wakeup.released_ms;
        snapshot->pending = s_wakeup.pending;
        snapshot->owned = s_prompt.decoder_owned && s_prompt.active_source == source;
        snapshot->playing = snapshot->owned && s_prompt.decoder_started;
        if (snapshot->owned && s_prompt.stop_failed) snapshot->error = D_ERR_IO;
#else
        snapshot->ready = 0U;
#endif
    } else if (source == D_LOCAL_PROMPT_POMODORO) {
        snapshot->event_id = snapshot->generation = s_prompt.state.event_id;
        snapshot->error = s_prompt.state.error;
        snapshot->pending = s_prompt.state.pending;
        snapshot->owned = s_prompt.decoder_owned && s_prompt.active_source == source;
        snapshot->playing = snapshot->owned && s_prompt.decoder_started;
    } else {
        snapshot->event_id = s_sources[source].request.event_id;
        snapshot->generation = s_sources[source].request.generation;
        snapshot->error = s_sources[source].error;
        snapshot->pending = s_sources[source].pending;
        snapshot->owned = s_alert_owner.token && s_alert_owner.request.source == source;
        snapshot->playing = s_prompt.decoder_owned && s_prompt.decoder_started && s_prompt.active_source == source;
        snapshot->ready = snapshot->ready && s_prompt.alert_backend_ready && volume.ready;
        if (s_sources[source].wanted && s_alert_owner.token && s_alert_owner.error != D_OK)
            snapshot->error = s_alert_owner.error;
        if (snapshot->owned) {
            if (s_alert_owner.error != D_OK) snapshot->error = s_alert_owner.error;
            if (snapshot->playing) {
                snapshot->event_id = s_alert_owner.request.event_id;
                snapshot->generation = s_alert_owner.request.generation;
            }
            if (snapshot->error == D_OK && s_prompt.decoder_owned && !s_prompt.decoder_started && s_alert_owner.start_issued &&
                (uint32_t)(now - s_alert_owner.request.created_ms) >=
                (source == D_LOCAL_PROMPT_ALARM ? D_LOCAL_PROMPT_HANDOFF_MS : 2000U)) snapshot->error = D_ERR_TIMEOUT;
        }
    }
    spin_unlock(&s_prompt_lock);
}
#endif

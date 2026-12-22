/** @file product_ui_media_runtime.h @brief 产品语音、闹铃、音乐及音量的所有者协调，不持有 SDK 句柄或页面对象。 */
#ifndef PRODUCT_UI_MEDIA_RUNTIME_H
#define PRODUCT_UI_MEDIA_RUNTIME_H
#include "framework/d_error.h"
#include <stdint.h>

/**
 * @brief 配置音乐策略，取得启动占用，绑定提示音及已启用的语音、电源回调。
 * @retval D_OK 全部绑定成功，或已绑定且本次未重复注册或重放启动票据。
 * @retval D_ERR_BUSY 正在绑定，或对端拒绝当前配置或注册。
 * @return 其他失败原样返回首个错误，跳过后续步骤。
 * @note 由 d_service_start_all() 在各对端初始化前调用。锁内认领和发布绑定状态，锁外调用各服务。
 *       部分失败保留已取得的 MUSIC_HOLD_STARTUP 和已注册的静态回调，重新绑定成功前禁止启动。
 *       重试从配置音乐策略开始，须在音乐服务尝试初始化前进行，此后重新配置返回 D_ERR_BUSY。
 */
d_err_t product_ui_media_runtime_bind(void);

/**
 * @brief 注册设备音量后端并同步初始音量，成功后发布启动结果并请求归还启动占用。
 * @retval D_OK 后端注册成功，启动占用可能仍在等待音乐服务确认归还。
 * @retval D_ERR_NOT_READY 绑定未完成或初始音量同步未就绪。仅凭此码无法区分两种情况。
 * @retval D_ERR_NO_MEMORY 音乐工作任务不可用且备用定时器创建失败。
 * @return 后端注册失败时原样返回其错误码。
 * @note 由 d_service_start_all() 在任务上下文中串行调用，注册会同步回调并可能等待。
 *       禁止在中断中调用、并发调用或从回调重入。媒体锁不覆盖定时器创建和后端注册。
 * @note 绑定未完成时不创建定时器、不注册后端、不推进释放。绑定成功后若首次启动失败，
 *       保留绑定和启动占用，不发布就绪。注册失败只删除本次新建的备用定时器。
 *       故障解除后调用方可串行重试，无需重新绑定。已有定时器可复用，重复启动会再次注册后端。
 */
d_err_t product_ui_media_runtime_start(void);

/**
 * @brief 查询产品媒体协调器是否已就绪。
 * @return 仅在绑定完成、启动成功且没有音量故障时返回非零，否则返回零。
 * @note 锁内只取当前快照，不等待启动占用归还。调用方仍须单独检查音乐服务和媒体卡状态。
 */
uint8_t product_ui_media_runtime_ready(void);

/**
 * @brief 为 OTA 固定客户端取得维护占用，发起音乐收敛。
 * @note 电源和 OTA 各自拥有独立占用位；受理占用不表示音乐已经停止。
 */
void product_ui_media_maintenance_begin(void);
/**
 * @brief 只在 OTA 已持有维护占用时等待音乐收敛。
 * @param[in] timeout_ms 最多等待毫秒数，零只检查当前状态。
 * @return OTA 无占用返回 D_OK；有占用时返回音乐完成结果或超时。
 * @note 只读，不重试停止。部分开始失败且未取得 OTA 占用时，不等待无关播放所有者。
 */
d_err_t product_ui_media_maintenance_wait(uint32_t timeout_ms);
/**
 * @brief OTA 取消时非阻塞检查音乐，停止失败时保留占用并请求一次重试。
 * @return 未取得占用或已空闲返回 D_OK，未完成返回 D_ERR_TIMEOUT，失败返回原错误。
 * @note 仅供 OTA 任务串行收尾。D_ERR_IO 重试与 release 共用本次占用的一次机会。
 *       不登记释放意图，后续须再次确认音乐及其他所有者空闲才可调用 release。
 */
d_err_t product_ui_media_maintenance_cancel_poll(void);
/**
 * @brief 持久记录 OTA 释放意图并尝试完成占用解除。
 * @return 已解除返回 D_OK；尚未完成返回 D_ERR_BUSY。
 * @note BUSY 不丢弃释放意图；音乐空闲回调及备用协调定时器继续推进，调用方不重试也可完成。其他客户端的占用不被清除。
 */
d_err_t product_ui_media_maintenance_release(void);
#endif

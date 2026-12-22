/**
 * @file    xiaole_wakeup.h
 * @brief   带会话代次与受检停止的小乐语音唤醒服务。
 * @author  D_Code
 */

#ifndef XIAOLE_WAKEUP_H
#define XIAOLE_WAKEUP_H

#include "framework/d_error.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 创建小乐唤醒工作任务，初始不占用麦克风。
 * @retval D_OK 工作任务已创建或服务已经初始化。
 * @retval D_ERR_IO 创建工作任务失败，服务仍未初始化。
 * @note 由生命周期管理方串行调用。重复初始化保留现有状态，启动监听须另行请求。
 */
d_err_t xiaole_wakeup_init(void);
/**
 * @brief 禁止新启动，受检停止后退出并等待工作任务。
 * @note 由生命周期管理方在可阻塞的后台任务调用，未初始化时直接返回。
 *       关停开始即撤销待投检测并拒绝新启动和普通停止。受检停止失败、仍有票据或停止投递
 *       在途时保留任务和未释放资源。EXIT 投递失败时重开票据入口，仍保持关停，可再次调用。
 */
void xiaole_wakeup_deinit(void);
/**
 * @brief 非阻塞请求启动指定会话代次的监听。
 * @param[in] generation 调用方的会话代次。DETECTED 事件携带实际监听采用的 uint32_t 代次。
 * @retval D_OK 启动命令已入队，或同代待机恢复已合并到尚未结束的有效检测。
 * @retval D_ERR_BUSY 正在关停、算法停止故障已锁存、停止票据未结算或已有 START 投递在途。
 * @retval D_ERR_NOT_READY 服务未初始化。
 * @retval D_ERR_FULL 启动命令未能入队。
 * @note 在停止锁内核对准入，锁外投递。从检测锁存到停录、首投和补投结束，同代恢复
 *       不另排 START，也不保证之后自动重开。换代 START 受理后撤销旧检测。
 *       受理不保证麦克风已打开，重复启动不改写正在监听的代次。消费者仍须拒绝
 *       已被停止、维护或后续会话作废的在途事件。
 */
d_err_t xiaole_wakeup_start(uint32_t generation);
/**
 * @brief 非阻塞投递停止监听命令。
 * @retval D_OK 命令已受理，撤销旧检测通知。
 * @retval D_ERR_NOT_READY 服务未初始化或已进入关停。
 * @retval D_ERR_FULL 停止命令未能入队。
 * @note 普通停止不提供释放确认。交接麦克风须用匹配的停止票据或 stop_wait 确认。
 */
d_err_t xiaole_wakeup_stop(void);
/**
 * @brief 封闭后续监听启动，提交或加入唯一的非阻塞停止事务。
 * @param[out] ticket 非空可写指针。成功写入非零停止编号，失败时有效输出置零。
 * @retval D_OK 已提交 STOP_ACK 或加入已提交的事务，仍须轮询完成结果。
 * @retval D_ERR_INVALID_ARG ticket 为空。
 * @retval D_ERR_NOT_READY 服务未初始化或退出前已封闭停止票据入口。
 * @retval D_ERR_BUSY START、普通 STOP 或 STOP_ACK 仍在投递。
 * @retval D_ERR_FULL STOP_ACK 未能入队。
 * @note 新建票据即在停止锁内封闭启动并撤销旧检测，锁外投递。返回忙或队满时内部仍保留
 *       原票据和启动限制，应再次调用本接口或 stop_wait 加入原事务，不能用零编号轮询。
 */
d_err_t xiaole_wakeup_stop_begin(uint32_t *ticket);
/**
 * @brief 核对并一次性消费指定停止事务的完成结果。
 * @param[in] ticket stop_begin 成功返回的非零编号。
 * @param[out] ready 非空可写指针。仅匹配的停止完成且编码器和算法均已释放时写 1，其余写 0。
 * @retval D_OK ready 为 0 时继续轮询，为 1 时已确认释放。
 * @retval D_ERR_INVALID_ARG ready 为空或 ticket 为零。
 * @retval D_ERR_NOT_FOUND 没有匹配的待结算票据，含已消费的编号。
 * @return 停止完成但收尾失败时返回底层错误。
 * @note 在停止锁内一次性消费匹配的完成结果，失败也结算票据，不能据此认定资源可用。
 *       交接执行者撤销后由生命周期任务接管。
 */
d_err_t xiaole_wakeup_stop_poll(uint32_t ticket, uint8_t *ready);
/**
 * @brief 后台提交或加入唯一停止请求，并等待完成确认。
 * @param[in] timeout_ms 已初始化时要求非零的等待毫秒数。
 * @retval D_OK 未初始化或受检停止成功。
 * @retval D_ERR_INVALID_ARG 已初始化且 timeout_ms 为零。
 * @retval D_ERR_TIMEOUT 等待期限内未取得完成结果。
 * @return 自动重试投递忙，其余提交或轮询错误原样返回。
 * @note 队满或超时不撤销占用票据，重试加入原事务。仅可在允许阻塞的后台任务调用，
 *       禁止在 UI 或小乐工作任务中等待。
 */
d_err_t xiaole_wakeup_stop_wait(uint32_t timeout_ms);
/**
 * @brief 读取监听任务是否正在启动或监听且编码器未报错。
 * @return 健康启动或监听返回 1；锁存编码器故障、停止中或已停止返回 0。
 * @note 仅为停止锁内的瞬时状态，返回 0 时仍可能有待投检测或占用资源。
 *       故障由工作任务收尾，交接麦克风仍须通过匹配的停止票据或 stop_wait 确认。
 */
int xiaole_wakeup_is_running(void);

#ifdef __cplusplus
}
#endif

#endif /* XIAOLE_WAKEUP_H */

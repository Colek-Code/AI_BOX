/**
 * @file    ble_service.h
 * @brief   以 WiFi 执行器受理与事件通知桥接 BLE 配网。
 * @note    GATT 操作保留在 D_ble_net_cfg.c（SDK 深度绑定）
 *          此模块提供事件驱动的桥接层
 */

#ifndef BLE_SERVICE_H
#define BLE_SERVICE_H

#include "framework/d_error.h"
#include <stdint.h>

/**
 * @brief 订阅 WiFi 状态事件，建立 BLE 配网的事件桥接。
 * @return 订阅成功返回 D_OK；任一订阅失败时撤销本服务订阅并返回 D_ERR_IO。
 * @note 不在此开启广播；必须等待 BT_STATUS_INIT_OK，由协议栈事件启动。
 */
d_err_t ble_service_init(void);

/**
 * @brief 向 WiFi 执行器提交收到的 BLE 配网意图。
 * @param[in] ssid 非空 SSID，复制到 WiFi 配网缓冲。
 * @param[in] pwd 非空密码字符串，允许空串表示开放网络。
 * @param[in] session_gen 提交命令的 GATT 会话代次。
 * @return 成功受理返回 D_OK，会话无效或已更换返回 D_ERR_NOT_READY，其他错误原样返回。
 * @note D_OK 仅表示独立 BLE 请求已入队。ATT 调用方在写入占用内先回复 connecting，
 *       再归还占用，由结果查询核对当前请求及实际尝试。提交失败只回复通用 failed。
 */
int ble_service_on_wifi_cfg(const char *ssid, const char *pwd, uint32_t session_gen);

/**
 * @brief 尝试独占一次配网数据写入及即时应答。
 * @return 成功返回 1，另一次写入或结果通知尚未结束时返回 0。
 * @note ATT 任务调用，不等待发送者。成功后必须调用 ble_service_wifi_write_end()。忙时由当前占用者统一回复失败。
 */
uint8_t ble_service_wifi_write_begin(void);

/**
 * @brief 结束配网写入，在即时应答之后处理期间到达的结果。
 * @note 仅写入占用者调用。可能同步复核 WiFi 快照并尝试发送，不能持有服务锁。
 */
void ble_service_wifi_write_end(void);

/**
 * @brief 按当前请求复核配网终态，合并并发到达的查询。
 * @param[in] request_id 工作任务复核提交失败或连接终态时传受理编号，事件或兼容查询传零。
 * @note 任务上下文调用，不能持有 WiFi 锁。写入期间推迟至应答之后重新取快照。
 *       每请求仅向提交会话尝试一次终态应答，不能确认手机收包。会话过期仍按链路事实更新广播意图。
 */
void ble_service_wifi_result_poll(uint32_t request_id);

/**
 * @brief 显式请求断开手机并重新开启配网广播。
 * @return 当前实现返回 D_OK，不确认广播命令最终生效。
 * @note 此显式入口绕过 WiFi 忙碌状态检查；仍有 GATT 连接时由断连完成事件续开广播。
 */
d_err_t ble_service_enter_reconfig_mode(void);

/**
 * @brief 撤销本服务持有的四类 WiFi 事件订阅。
 */
void ble_service_deinit(void);

#endif /* BLE_SERVICE_H */

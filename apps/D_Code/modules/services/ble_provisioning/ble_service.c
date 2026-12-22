/**
 * @file    ble_service.c
 * @brief   BLE 配网事件桥接，广播依据当前 WiFi 事实控制。
 */

#include "config/app_config.h"

#if D_FEATURE_BLE_PROVISION

#include "ble_service.h"
#include "framework/d_event_bus.h"
#include "framework/d_log.h"
#include "framework/d_event_payloads.h"
#include "d_ble_net_cfg.h"
#include "modules/services/wifi/wifi_service.h"
#include "system/includes.h"
#include "system/spinlock.h"
#include <string.h>

#define TAG "BLE_SVC"

//*********************************************************************************//
//                              WiFi 事件订阅                                        //
//*********************************************************************************//

/* 自旋锁只保护占用交接。写入和结果发送互斥，查询 WiFi、操作 GATT 均在锁外。 */
static DEFINE_SPINLOCK(s_reply_lock);
static uint8_t s_is_reply_busy;     /* ATT 写入或结果发送正在使用应答通道。 */
static uint8_t s_has_result_pending; /* 占用期间到达了新的结果查询。 */
static uint32_t s_pending_request_id; /* 暂缓的工作任务编号，零表示总线要求复核当前链路。 */
static uint8_t s_has_rejected_write; /* 通道忙时合并拒绝应答，排在当前消息之后。 */
static uint32_t s_rejected_session_gen; /* 延后的拒绝应答只发给原会话。 */
static uint32_t s_request_session_gen; /* 应答通道占用者随 WiFi 单槽受理更新。 */
static uint8_t s_awaiting_terminal; /* STA 中途掉线会先清空 WiFi 请求编号。 */
static uint32_t s_notified_request_id; /* 仅由应答通道占用者访问，不依赖旧 STA 断连复位。 */

/**
 * @brief 复核请求与实际尝试的归属，按当前链路事实维护广播。
 * @param[in] request_id 非零时只处理指定请求的提交失败或连接终态。
 * @note 仅由应答通道占用者调用。总线事件无尝试编号，不能直接作为结果。
 */
static void ble_svc_report_wifi_result(uint32_t request_id)
{
    wifi_service_ble_result_t status;
    wifi_service_get_ble_result(&status);
    if (request_id != 0U && request_id != status.request_id) {
        return;
    }
    if (request_id != 0U && request_id == s_notified_request_id) {
        return; /* 工作任务补查不能重复断开手机。 */
    }
    const uint32_t active_gen = d_ble_net_cfg_get_session_gen();
    const uint32_t session_gen = (status.request_id || s_awaiting_terminal) ?
        s_request_session_gen : active_gen;
    const uint8_t is_current = session_gen != 0U && session_gen == active_gen;
    if (status.is_submit_failed) {
        s_awaiting_terminal = 0U;
        if (status.request_id != 0U && s_notified_request_id != status.request_id) {
            s_notified_request_id = status.request_id;
            if (is_current) d_ble_send_session_response(session_gen, "{\"status\":2,\"msg\":\"failed\"}");
        }
        /* 已提交失败的请求不再等待认领，仍按实际离线状态恢复配网广播。 */
    } else if (status.request_id != 0U && status.attempt_id == 0U) {
        return; /* 新目标仍未认领，旧链路的成功或失败均不得改变配网状态。 */
    }
    const uint8_t is_matched = status.request_id != 0U && status.attempt_id != 0U &&
        status.completed_attempt == status.attempt_id;
    if (status.state == WIFI_SERVICE_CONN_CONNECTED) {
        s_awaiting_terminal = 0U;
        if (is_matched && s_notified_request_id != status.request_id) {
            s_notified_request_id = status.request_id;
            if (is_current && ble_connected_net_notify(session_gen) != 0) {
                LOGW(TAG, "BLE success response formatting failed");
            }
        }
        d_ble_net_cfg_set_adv(0);
        return;
    }
    if (status.state == WIFI_SERVICE_CONN_CONNECTING ||
        status.state == WIFI_SERVICE_CONN_ASSOCIATED) {
        return;
    }
    if (is_matched && status.state == WIFI_SERVICE_CONN_ERROR &&
        s_notified_request_id != status.request_id) {
        s_awaiting_terminal = 0U;
        s_notified_request_id = status.request_id;
        const char *message = "{\"status\":2,\"msg\":\"failed\"}";
        if (status.error == WIFI_SERVICE_ERR_NOT_FOUND) {
            message = "{\"status\":3,\"msg\":\"ssid_not_found\"}";
        } else if (status.error == WIFI_SERVICE_ERR_ASSOC_FAIL) {
            message = "{\"status\":4,\"msg\":\"wrong_pwd\"}";
        }
        if (is_current) d_ble_send_session_response(session_gen, message);
    }
    d_ble_net_cfg_set_wifi_adv(1, session_gen);
}

/** @brief 非阻塞取得配网写入占用；完整合同见 ble_service.h。 */
uint8_t ble_service_wifi_write_begin(void)
{
    const uint32_t session_gen = d_ble_net_cfg_get_session_gen();
    spin_lock(&s_reply_lock);
    const uint8_t can_write = !s_is_reply_busy;
    if (can_write) {
        s_is_reply_busy = 1U;
    } else {
        s_has_rejected_write = 1U;
        s_rejected_session_gen = session_gen;
    }
    spin_unlock(&s_reply_lock);
    return can_write;
}

/** @brief 归还应答通道并复核暂缓的结果；完整合同见 ble_service.h。 */
void ble_service_wifi_write_end(void)
{
    spin_lock(&s_reply_lock);
    while (s_has_result_pending || s_has_rejected_write) {
        const uint8_t has_result = s_has_result_pending;
        const uint8_t has_rejection = s_has_rejected_write;
        const uint32_t rejected_gen = s_rejected_session_gen;
        const uint32_t request_id = s_pending_request_id;
        s_has_result_pending = 0U;
        s_has_rejected_write = 0U;
        spin_unlock(&s_reply_lock);
        if (has_result) ble_svc_report_wifi_result(request_id);
        if (has_rejection) d_ble_send_session_response(rejected_gen, "{\"status\":2,\"msg\":\"failed\"}");
        spin_lock(&s_reply_lock);
    }
    s_is_reply_busy = 0U;
    spin_unlock(&s_reply_lock);
}

/** @brief 按当前请求查询配网终态；完整合同见 ble_service.h。 */
void ble_service_wifi_result_poll(uint32_t request_id)
{
    spin_lock(&s_reply_lock);
    if (s_is_reply_busy) {
        /* 总线查询覆盖当前链路，单独的后台补查必须保留编号以拒绝重复收尾。 */
        if (!s_has_result_pending || s_pending_request_id != 0U) {
            s_pending_request_id = request_id;
        }
        s_has_result_pending = 1U;
        spin_unlock(&s_reply_lock);
        return;
    }
    s_is_reply_busy = 1U;
    spin_unlock(&s_reply_lock);
    ble_svc_report_wifi_result(request_id);
    ble_service_wifi_write_end();
}

/**
 * @brief 复核已连接事件对应的当前请求。
 * @param[in] evt 事件总线借用的连接通知。
 * @param[in] ctx 订阅上下文，本实现不使用。
 */
static void on_wifi_connected(const d_event_t *evt, void *ctx)
{
    if (evt != NULL && evt->id == EVT_WIFI_CONNECTED) {
        ble_service_wifi_result_poll(0U);
    }
}

/**
 * @brief 收到断连事件后按当前 WiFi 状态评估配网广播。
 * @param[in] evt WiFi 已断开事件。
 * @param[in] ctx 订阅上下文，本实现不使用。
 */
static void on_wifi_disconnected(const d_event_t *evt, void *ctx)
{
    if ((evt == NULL) || (evt->id != EVT_WIFI_DISCONNECTED)) {
        return;
    }
    ble_service_wifi_result_poll(0U);
}

/**
 * @brief 收到 SSID 未找到事件后复核当前尝试。
 * @param[in] evt SSID 未找到事件。
 * @param[in] ctx 订阅上下文，本实现不使用。
 */
static void on_wifi_ssid_not_found(const d_event_t *evt, void *ctx)
{
    if ((evt == NULL) || (evt->id != EVT_WIFI_SSID_NOT_FOUND)) {
        return;
    }
    ble_service_wifi_result_poll(0U);
}

/**
 * @brief 收到连接失败事件后复核当前尝试。
 * @param[in] evt WiFi 连接失败事件。
 * @param[in] ctx 订阅上下文，本实现不使用。
 */
static void on_wifi_connect_fail(const d_event_t *evt, void *ctx)
{
    if ((evt == NULL) || (evt->id != EVT_WIFI_CONNECT_FAIL)) {
        return;
    }
    ble_service_wifi_result_poll(0U);
}

//*********************************************************************************//
//                              BLE → WiFi 配网请求                                 //
//*********************************************************************************//

/**
 * @brief 向 WiFi 执行器提交收到的 BLE 配网意图；完整合同见 ble_service.h。
 */
int ble_service_on_wifi_cfg(const char *ssid, const char *pwd, uint32_t session_gen)
{
    if (!ssid || !pwd) return D_ERR_INVALID_ARG;
    if (!session_gen || session_gen != d_ble_net_cfg_get_session_gen()) return D_ERR_NOT_READY;
    if (wifi_service_configuration_is_held()) return D_ERR_BUSY;
    wifi_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strncpy(cfg.ssid, ssid, sizeof(cfg.ssid) - 1);
    strncpy(cfg.pwd,  pwd,  sizeof(cfg.pwd)  - 1);

    /* ATT 归还通道前不会处理终态，拒绝入队时保留原请求的会话。 */
    const d_err_t result = wifi_service_connect_ui(cfg.ssid, cfg.pwd);
    if (result == D_OK) {
        s_request_session_gen = session_gen;
        s_awaiting_terminal = 1U;
    }
    return result;
}

/**
 * @brief 显式请求断开手机并重新开启配网广播；完整合同见 ble_service.h。
 */
d_err_t ble_service_enter_reconfig_mode(void)
{
    ble_app_disconnect();
    d_ble_net_cfg_set_adv(1);
    LOGI(TAG, "BLE reconfig adv enabled");
    return D_OK;
}

//*********************************************************************************//
//                              公共 API                                            //
//*********************************************************************************//

/**
 * @brief 订阅 WiFi 状态事件，建立 BLE 配网的事件桥接；完整合同见 ble_service.h。
 */
d_err_t ble_service_init(void)
{
    LOGI(TAG, "BLE 服务初始化");

    /* 订阅 WiFi 状态事件：连上关广播，断开/失败开广播 */
    if ((d_event_subscribe(EVT_WIFI_CONNECTED, on_wifi_connected, NULL) != 0) ||
        (d_event_subscribe(EVT_WIFI_DISCONNECTED, on_wifi_disconnected, NULL) != 0) ||
        (d_event_subscribe(EVT_WIFI_SSID_NOT_FOUND, on_wifi_ssid_not_found, NULL) != 0) ||
        (d_event_subscribe(EVT_WIFI_CONNECT_FAIL, on_wifi_connect_fail, NULL) != 0)) {
        ble_service_deinit();
        LOGE(TAG, "WiFi 状态事件订阅失败");
        return D_ERR_IO;
    }

    /*
     * 注意：不能在这里调用 config_network_start()！
     * 因为 btctrler/btstack 在 Phase 5 之后才完成初始化。
     * BLE 广播必须在 BT_STATUS_INIT_OK 事件之后才能启动。
     * → 由 D_ble_net_cfg.c 中 bt_connction_status_event_handler() 处理
     */

    return D_OK;
}

/**
 * @brief 撤销本服务持有的四类 WiFi 事件订阅；完整合同见 ble_service.h。
 */
void ble_service_deinit(void)
{
    d_event_unsubscribe(EVT_WIFI_CONNECTED,     on_wifi_connected);
    d_event_unsubscribe(EVT_WIFI_DISCONNECTED,  on_wifi_disconnected);
    d_event_unsubscribe(EVT_WIFI_SSID_NOT_FOUND, on_wifi_ssid_not_found);
    d_event_unsubscribe(EVT_WIFI_CONNECT_FAIL,   on_wifi_connect_fail);
}

#endif /* D_FEATURE_BLE_PROVISION */

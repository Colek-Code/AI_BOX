/** @file qwen_full_credential.h @brief 全托管 License 首次注册与断电恢复的设备存储边界。 */
#ifndef QWEN_FULL_CREDENTIAL_H
#define QWEN_FULL_CREDENTIAL_H
#include "framework/d_error.h"
#include <stdint.h>

#define QWEN_FULL_VM_INTENT 34U
#define QWEN_FULL_VM_CERT   35U
#define QWEN_FULL_FORMAT_110 0x010100U
#define QWEN_FULL_FORMAT_131 0x010301U

/**
 * @brief 判断当前固件是否为使用独立证书区的全托管产品配置。
 * @return 启用独立证书区且认证模式为全托管返回非零，否则返回 0。
 */
int qwen_full_credential_enabled(void);
/**
 * @brief 在 SDK 启动前恢复独立证书；独立槽均空时继续检查旧 VM16、33。
 * @param[in] identity 注册归属摘要，32 字节。
 * @param[in] format SDK 序列化格式。
 * @return D_OK 可启动；有未完成注册、损坏、未知格式或身份冲突时返回错误并保留原记录。
 * @note open、reserve、commit 由 Qwen 唯一工作任务串行调用，均可能访问 Flash。
 */
d_err_t qwen_full_credential_open(const uint8_t identity[32], uint32_t format);
/**
 * @brief 使用原物理 16、33 的产品在 SDK 初始化前核对并载入凭据。
 * @param[in] identity 注册归属摘要，32 字节。
 * @retval D_OK 空槽可启动，或旧槽记录归属与布局均核对通过。
 * @retval D_ERR_INVALID_ARG 参数指针为空。
 * @retval D_ERR_IO 旧槽单边缺失、损坏或归属不匹配。
 */
d_err_t qwen_legacy_credential_open(const uint8_t identity[32]);
/**
 * @brief 查询最近一次打开凭据时是否确认旧注册归属冲突。
 * @return 旧注册布局和归属记录均有效但不匹配且不可并存时返回非零，其他情况返回零。
 * @note 由唯一工作任务在打开返回后串行查询，不访问 VM。下次打开时清零，零不表示打开成功。
 */
int qwen_credential_owner_mismatched(void);
/**
 * @brief 查询本次准备的独立存储是否允许发起首次注册。
 * @return 允许发起首次注册返回非零，否则返回 0。
 * @note 由唯一工作任务查询。
 */
int qwen_full_credential_can_register(void);
/**
 * @brief 首次发送注册请求前，将本次申请标识写入 Flash 并读回。
 * @retval D_OK 已保留注册意图，或复用本次启动未发出的延后意图。
 * @retval D_ERR_NOT_READY 当前阶段不允许保留。
 * @retval D_ERR_IO 意图记录写入或回读核对失败。
 * @note 已经申请过的身份不能再次认领。
 */
d_err_t qwen_full_credential_reserve(void);
/** @brief 已核验意图后收到取消且尚未尝试 HTTP 首字节写入，仅当前启动允许复用该意图。 */
void qwen_full_credential_defer_unsent(void);
/**
 * @brief 查询持久化记录是否已完整恢复。
 * @return 已恢复返回非零（此时 SDK 身份不符须停止），否则返回 0。
 * @note 由工作任务读取。
 */
int qwen_full_credential_restored(void);
/**
 * @brief 官方 SDK 已确认注册、设备凭据与归属已导出后保存快照并回读。
 * @retval D_OK 证书快照已落盘并回读一致。
 * @retval D_ERR_NOT_READY 当前不处于已保留注册意图阶段。
 * @retval D_ERR_IO 副本校验失败或 Flash 写入回读失败。
 */
d_err_t qwen_full_credential_commit(void);
/**
 * @brief SDK 或归属回调读取当前运行副本。
 * @param[in] id 逻辑槽编号（16 或 33）。
 * @param[out] bytes 接收运行副本数据的调用方缓冲区。
 * @param[in] capacity 缓冲区字节容量。
 * @return 成功返回实际读取字节数；参数非法返回 D_ERR_INVALID_ARG；容量不足返回 VM_DATA_LEN_ERR。
 */
int qwen_full_credential_read(uint16_t id, void *bytes, uint16_t capacity);
/**
 * @brief SDK 或归属回调暂存本次运行的数据。
 * @param[in] id 逻辑槽编号（16 或 33）。
 * @param[in] bytes 待写入的运行副本数据。
 * @param[in] length 待写入字节数。
 * @return 成功返回写入长度；参数非法返回 D_ERR_INVALID_ARG；超长返回 VM_DATA_LEN_ERR。
 * @note 挂起和最终提交由工作任务持有。
 */
int qwen_full_credential_write(uint16_t id, const void *bytes, uint16_t length);
#endif

/** @file d_local_prompt_decoder.h @brief 由 local_prompt 任务独占的 PCM 提示音解码适配。 */
#ifndef D_LOCAL_PROMPT_DECODER_H
#define D_LOCAL_PROMPT_DECODER_H
#include "framework/d_error.h"
#include <stdint.h>

/** 单次提醒、循环闹铃和单次唤醒分别选择独立的读流策略。 */
#define D_PROMPT_PCM_ONCE 0U
#define D_PROMPT_PCM_REPEAT 1U
#define D_PROMPT_PCM_WAKEUP 2U

/** @brief SDK 的 DAC 校准记录读取状态。 */
typedef enum {
    D_LOCAL_PROMPT_DAC_TRIM_ABSENT = 0, /**< 读前、读后都确认无此索引。 */
    D_LOCAL_PROMPT_DAC_TRIM_PRESENT,    /**< 读取完整的 8 字节记录。 */
    D_LOCAL_PROMPT_DAC_TRIM_UNKNOWN,    /**< 记录异常或无法确认是否缺失。 */
} d_local_prompt_dac_trim_state_e;

/**
 * @brief 只读检查 SDK 的 DAC 校准记录。
 * @return 完整读取返回 PRESENT，确认缺失返回 ABSENT，其他情况返回 UNKNOWN。
 * @note 仅由空闲的提示音任务在锁外调用，栈上查询缓冲与解码 OPEN 分时使用。
 */
d_local_prompt_dac_trim_state_e d_local_prompt_decoder_dac_trim_state(void);
/**
 * @brief 以零音量打开一次性 PCM 解码器，交由 SDK 准备 DAC，不提交 START。
 * @param[in] generation 非零的预热代次。
 * @return D_OK 表示 OPEN 成功，其他值表示占用、内存或解码错误。
 * @note 仅由提示音任务串行调用，OPEN 可能阻塞。无论成功与否，调用方均须通过
 *       d_local_prompt_decoder_stop() 确认释放，释放后另行读回校准状态。
 */
d_err_t d_local_prompt_decoder_prepare_dac(uint32_t generation);

/**
 * @brief 以单次模式打开并启动提示音解码。
 * @param[in] generation 非零播放代次。
 * @param[in] volume 0～100 的播放音量。
 * @return D_OK 表示启动命令成功；其余为占用、内存或解码错误。
 * @note 失败时可能保留打开的服务，调用方须继续通过 stop 确认收尾。
 */
d_err_t d_local_prompt_decoder_start(uint32_t generation, uint8_t volume);
/**
 * @brief 以循环模式打开并启动闹铃提示音。
 * @param[in] generation 非零播放代次。
 * @param[in] volume 0～100 的播放音量。
 * @return D_OK 表示启动命令成功；其余为占用、内存或解码错误。
 * @note 循环由虚拟 PCM 长度实现；失败后的服务收尾由调用方执行 stop。
 */
d_err_t d_local_prompt_decoder_start_alarm(uint32_t generation, uint8_t volume);
/**
 * @brief 在 OPEN 后、START 前再次核实播放所有者。
 * @param[in] generation 非零播放代次。
 * @param[in] volume 0～100 的音量。
 * @param[in] pattern 唤醒使用 16 kHz 单次波形，其他提示音为 8 kHz，仅闹铃按静音间隔循环。
 * @param[in] permit_start 可选启动准入回调；传入当前代次。
 * @return D_OK 表示 START 成功；检查回调拒绝时透传其错误，其余返回占用、内存或 I/O 错误。
 * @note 提示音任务串行调用，OPEN 和 START 均可能阻塞。准入或启动失败仍需受检停止。
 *       START 返回仅确认请求结果，调用方须复核在途取消，物理出声需另行测量。
 */
d_err_t d_local_prompt_decoder_start_checked(uint32_t generation, uint8_t volume, uint8_t pattern,
    d_err_t (*permit_start)(uint32_t generation));
/**
 * @brief 停止已打开的解码器并关闭服务。
 * @return D_OK 表示服务为空或已关闭；D_ERR_IO 表示 STOP 失败且服务仍保留。
 * @note STOP 失败时不宣称释放，调用方保留所有权并重试。
 */
d_err_t d_local_prompt_decoder_stop(void);
/**
 * @brief 设置当前解码器音量。
 * @param[in] volume 0～100 的音量。
 * @return 越界返回 D_ERR_INVALID_ARG；未打开或设置成功返回 D_OK；请求失败返回 D_ERR_IO。
 */
d_err_t d_local_prompt_decoder_volume(uint8_t volume);
/**
 * @brief 读取当前播放是否收到结束或错误事件。
 * @return 非零表示已收到终止事件，0 表示尚未收到。
 */
uint8_t d_local_prompt_decoder_finished(void);
/**
 * @brief 读取当前播放的事件结果。
 * @return 初始及正常结束为 D_OK；错误事件置为 D_ERR_IO。
 */
d_err_t d_local_prompt_decoder_result(void);
#endif

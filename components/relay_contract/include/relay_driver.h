/**
 * @file    relay_driver.h
 * @brief   core 执行层：GPIO 输出、互锁、状态缓存、rev 计数器与 NVS 持久化。
 *
 * @section writer 单一写者模型
 * 本文件所有会改变物理引脚的接口，**只允许由 relay 任务（core/relay_proto.c）调用**。
 * 三个适配器绝不直接触碰 GPIO，从根上消除并发写冲突与互锁竞态。
 */

#pragma once
#include "relay_system.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 配置 GPIO、置安全态、按 restore 策略恢复上次状态。 */
esp_err_t relay_driver_init(void);

/**
 * @brief 执行单通道动作。
 * @param ch 通道号 1..count
 * @param op 0=断开 1=闭合 2=翻转
 * @return ESP_OK / ESP_ERR_INVALID_ARG / ESP_ERR_INVALID_STATE（未过最小间隔）
 * @note  打开某通道前会自动断开互锁组内的另一路；成功后 rev++ 并持久化。
 */
esp_err_t relay_driver_set(uint8_t ch, uint8_t op);

/**
 * @brief 点动：闭合通道（定时断开由 proto_schedule_pulse_off 安排）。
 * @param ms 保持时间 50..60000 ms
 */
esp_err_t relay_driver_pulse(uint8_t ch, uint32_t ms);

/** @brief 由 relay 任务在点动到期时断开通道。 */
esp_err_t relay_driver_pulse_off(uint8_t ch);

/**
 * @brief 拷贝当前全部通道状态。
 * @param out 输出数组，至少容纳 max 个 relay_point_t
 * @param max out 容量
 * @return 实际写入个数（= min(配置路数, max)）
 */
int relay_driver_get(relay_point_t *out, int max);

/** @brief 状态修订号；每次物理状态变化自增，用于判断是否需要主动上报。 */
uint32_t relay_driver_rev(void);

/** @brief 配置热更新后重新配置 GPIO 并强制重写全部引脚。 */
esp_err_t relay_driver_update_cfg(void);
/** @brief 将本批状态快照交给后台 NVS 任务。仅由 relay 任务调用。 */
void relay_driver_schedule_save(void);

#ifdef __cplusplus
}
#endif
